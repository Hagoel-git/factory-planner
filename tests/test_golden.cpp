#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <cmath>
#include <cstdlib>
#include <vector>

#include "core/data/GameData.h"
#include "core/data/GameDataManager.h"
#include "core/data/GameDataScanner.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/NodeLayout.h"
#include "services/ProjectIo.h"
#include "services/SettingsManager.h"
#include "common/FilesystemUtils.h"

namespace {

/**
 * Helper to locate the v4 test game data directory and the Satisfactory v3_compat game.json file.
 */
std::pair<std::filesystem::path, std::filesystem::path> locateSatisfactoryGameData() {
#ifdef FP_TEST_DATA_DIR
    {
        const std::filesystem::path dir(FP_TEST_DATA_DIR);
        const std::filesystem::path candidateFile = dir / "satisfactory_v3_compat" / "game.json";
        std::error_code ec;
        if (std::filesystem::exists(candidateFile, ec) && !ec) {
            return {dir, candidateFile};
        }
    }
#endif
    return {};
}

} // namespace

class GoldenTest : public ::testing::Test {
protected:
    GameData satisfactoryGameData;
    AppSettings origSettings;
    std::filesystem::path gameDataDir;
    std::filesystem::path gameDataFile;

    void SetUp() override {
        origSettings = SettingsManager::instance().getSettings();

        auto [dir, file] = locateSatisfactoryGameData();
        ASSERT_FALSE(file.empty()) << "Could not locate tests/data/satisfactory_v3_compat/game.json";
        gameDataDir = dir;
        gameDataFile = file;

        AppSettings testSettings = origSettings;
        testSettings.gameDataPath = gameDataDir;
        SettingsManager::instance().setSettings(testSettings);

        GameDataManager gdm;
        std::string error;
        ASSERT_TRUE(gdm.loadFromFile(gameDataFile, error)) << "Failed to load Satisfactory v4 data: " << error;
        satisfactoryGameData = gdm.current();
    }

    void TearDown() override {
        SettingsManager::instance().setSettings(origSettings);
    }

    static void setClock(FactoryGraph& graph, uint64_t nodeId, double clockPct) {
        ASSERT_TRUE(graph.setNodeParam(nodeId, "clock", gamedata::ParamValue::number(clockPct)));
    }

    static void setOutputMult(FactoryGraph& graph, uint64_t nodeId, double multPct) {
        ASSERT_TRUE(graph.setNodeParam(nodeId, "output_mult", gamedata::ParamValue::number(multPct)));
    }

    static void setConstraintPerMin(FactoryGraph& graph, uint64_t portId, double ratePerMin) {
        ASSERT_TRUE(graph.setPortConstraint(portId, graph.fromDisplayRate(ratePerMin)));
    }

    static double portRatePerMin(const FactoryGraph& graph, uint64_t portId) {
        const Port* p = graph.getPort(portId);
        return p ? graph.toDisplayRate(p->rate) : 0.0;
    }

    static double portExcessPerMin(const FactoryGraph& graph, uint64_t portId) {
        const Port* p = graph.getPort(portId);
        return p ? graph.toDisplayRate(p->excess_rate) : 0.0;
    }

    static double connRatePerMin(const FactoryGraph& graph, uint64_t connId) {
        const Connection* c = graph.getConnection(connId);
        return c ? graph.toDisplayRate(c->rate) : 0.0;
    }
};

// =============================================================================
// Task 1: Project Round-Trip Golden Test
// Programmatically build graphs (multiple nodes, multi-port recipes, fan-out/fan-in,
// constraints, custom clock speed & output multiplier parameters, node positions),
// save with ProjectIO, load again, and assert full equality.
// =============================================================================

TEST_F(GoldenTest, ProjectRoundTrip_MultiPortFanOutFanInConstraintsParametersPositions) {
    // Runs 100% headlessly (no ImGui / NodeEditor / GLFW context).
    FactoryGraph origGraph(satisfactoryGameData);

    // Node 1: Miner 1 ("iron-ore", 0 inputs, 1 output "iron-ore")
    const auto* recOre = satisfactoryGameData.findRecipe("iron-ore");
    ASSERT_NE(recOre, nullptr);
    uint64_t n1 = origGraph.addNode(recOre->name, "iron-ore");
    setClock(origGraph, n1, 125.0);
    setOutputMult(origGraph, n1, 100.0);
    Vec2 pos1{100.0f, 150.0f};
    ASSERT_TRUE(origGraph.setNodePosition(n1, pos1));
    setConstraintPerMin(origGraph, origGraph.getNode(n1)->output_ports[0], 120.0);

    // Node 2: Miner 2 ("iron-ore") - for fan-in into Smelter input port
    uint64_t n2 = origGraph.addNode(recOre->name, "iron-ore");
    setClock(origGraph, n2, 75.0);
    setOutputMult(origGraph, n2, 100.0);
    Vec2 pos2{100.0f, 350.0f};
    ASSERT_TRUE(origGraph.setNodePosition(n2, pos2));
    setConstraintPerMin(origGraph, origGraph.getNode(n2)->output_ports[0], 60.0);

    // Node 3: Smelter ("iron-ingot", 1 in "iron-ore", 1 out "iron-ingot")
    // Receives fan-in from Miner 1 and Miner 2; fans out to Plate and Rod constructors
    const auto* recIngot = satisfactoryGameData.findRecipe("iron-ingot");
    ASSERT_NE(recIngot, nullptr);
    uint64_t n3 = origGraph.addNode(recIngot->name, "iron-ingot");
    setClock(origGraph, n3, 100.0);
    setOutputMult(origGraph, n3, 150.0);
    Vec2 pos3{350.0f, 250.0f};
    ASSERT_TRUE(origGraph.setNodePosition(n3, pos3));
    setConstraintPerMin(origGraph, origGraph.getNode(n3)->input_ports[0], 90.0);

    // Node 4: Plate Constructor ("iron-plate", 1 in "iron-ingot", 1 out "iron-plate")
    const auto* recPlate = satisfactoryGameData.findRecipe("iron-plate");
    ASSERT_NE(recPlate, nullptr);
    uint64_t n4 = origGraph.addNode(recPlate->name, "iron-plate");
    setClock(origGraph, n4, 110.0);
    setOutputMult(origGraph, n4, 100.0);
    Vec2 pos4{600.0f, 150.0f};
    ASSERT_TRUE(origGraph.setNodePosition(n4, pos4));

    // Node 5: Rod Constructor ("iron-rod", 1 in "iron-ingot", 1 out "iron-rod")
    const auto* recRod = satisfactoryGameData.findRecipe("iron-rod");
    ASSERT_NE(recRod, nullptr);
    uint64_t n5 = origGraph.addNode(recRod->name, "iron-rod");
    setClock(origGraph, n5, 90.0);
    setOutputMult(origGraph, n5, 100.0);
    Vec2 pos5{600.0f, 350.0f};
    ASSERT_TRUE(origGraph.setNodePosition(n5, pos5));

    // Node 6: Screw Constructor ("screw", 1 in "iron-rod", 1 out "screw")
    const auto* recScrew = satisfactoryGameData.findRecipe("screw");
    ASSERT_NE(recScrew, nullptr);
    uint64_t n6 = origGraph.addNode(recScrew->name, "screw");
    setClock(origGraph, n6, 100.0);
    setOutputMult(origGraph, n6, 100.0);
    Vec2 pos6{850.0f, 350.0f};
    ASSERT_TRUE(origGraph.setNodePosition(n6, pos6));

    // Node 7: Multi-port Assembler ("reinforced-iron-plate", 2 inputs, 1 output)
    const auto* recRfp = satisfactoryGameData.findRecipe("reinforced-iron-plate");
    ASSERT_NE(recRfp, nullptr);
    uint64_t n7 = origGraph.addNode(recRfp->name, "reinforced-iron-plate");
    ASSERT_EQ(origGraph.getNode(n7)->input_ports.size(), 2);
    ASSERT_EQ(origGraph.getNode(n7)->output_ports.size(), 1);
    setClock(origGraph, n7, 140.0);
    setOutputMult(origGraph, n7, 200.0);
    Vec2 pos7{1100.0f, 250.0f};
    ASSERT_TRUE(origGraph.setNodePosition(n7, pos7));
    setConstraintPerMin(origGraph, origGraph.getNode(n7)->output_ports[0], 25.0);

    // Node 8: Multi-port Refinery ("plastic", 1 input "crude-oil", 2 outputs: "plastic" and "heavy-oil-residue")
    const auto* recPlastic = satisfactoryGameData.findRecipe("plastic");
    ASSERT_NE(recPlastic, nullptr);
    uint64_t n8 = origGraph.addNode(recPlastic->name, "plastic");
    ASSERT_EQ(origGraph.getNode(n8)->input_ports.size(), 1);
    ASSERT_EQ(origGraph.getNode(n8)->output_ports.size(), 2);
    setClock(origGraph, n8, 100.0);
    setOutputMult(origGraph, n8, 100.0);
    Vec2 pos8{350.0f, 500.0f};
    ASSERT_TRUE(origGraph.setNodePosition(n8, pos8));
    setConstraintPerMin(origGraph, origGraph.getNode(n8)->output_ports[0], 40.0);
    setConstraintPerMin(origGraph, origGraph.getNode(n8)->output_ports[1], 20.0);

    // Connections:
    // Fan-in: Miner 1 and Miner 2 both connect to Smelter's single input port
    uint64_t c1 = origGraph.addConnection(origGraph.getNode(n1)->output_ports[0], origGraph.getNode(n3)->input_ports[0]);
    uint64_t c2 = origGraph.addConnection(origGraph.getNode(n2)->output_ports[0], origGraph.getNode(n3)->input_ports[0]);
    ASSERT_NE(c1, (uint64_t)-1);
    ASSERT_NE(c2, (uint64_t)-1);

    // Fan-out: Smelter's single output port connects to Plate Constructor and Rod Constructor
    uint64_t c3 = origGraph.addConnection(origGraph.getNode(n3)->output_ports[0], origGraph.getNode(n4)->input_ports[0]);
    uint64_t c4 = origGraph.addConnection(origGraph.getNode(n3)->output_ports[0], origGraph.getNode(n5)->input_ports[0]);
    ASSERT_NE(c3, (uint64_t)-1);
    ASSERT_NE(c4, (uint64_t)-1);

    // Intermediate wire: Rod Constructor -> Screw Constructor
    uint64_t c5 = origGraph.addConnection(origGraph.getNode(n5)->output_ports[0], origGraph.getNode(n6)->input_ports[0]);
    ASSERT_NE(c5, (uint64_t)-1);

    // Convergence into multi-port Assembler:
    // Plate Constructor -> Assembler input 0 ("iron-plate")
    // Screw Constructor -> Assembler input 1 ("screw")
    uint64_t c6 = origGraph.addConnection(origGraph.getNode(n4)->output_ports[0], origGraph.getNode(n7)->input_ports[0]);
    uint64_t c7 = origGraph.addConnection(origGraph.getNode(n6)->output_ports[0], origGraph.getNode(n7)->input_ports[1]);
    ASSERT_NE(c6, (uint64_t)-1);
    ASSERT_NE(c7, (uint64_t)-1);

    std::filesystem::path tempPath = std::filesystem::temp_directory_path() / "golden_roundtrip_test.fpp";
    bool saveOk = ProjectIO::saveProject(tempPath.string(), origGraph);
    ASSERT_TRUE(saveOk);

    // Verify v2 JSON format: format_version == 2, pos serialized, size NEVER serialized
    {
        std::ifstream ifs(tempPath);
        ASSERT_TRUE(ifs.is_open());
        nlohmann::json savedJson;
        ifs >> savedJson;
        EXPECT_EQ(savedJson.at("format_version").get<int>(), 2);
        EXPECT_TRUE(savedJson.contains("camera"));
        EXPECT_FALSE(savedJson.contains("editor_settings"));
        for (const auto& nj : savedJson.at("graph_data").at("nodes")) {
            EXPECT_TRUE(nj.contains("pos"));
            EXPECT_FALSE(nj.contains("size"));
        }
    }

    FactoryGraph loadedGraph(satisfactoryGameData);
    bool loadOk = ProjectIO::loadProject(tempPath.string(), loadedGraph);
    ASSERT_TRUE(loadOk);

    // --- Assert Full Graph Equality ---

    // 1. Nodes count and attributes
    const auto& origNodes = origGraph.getNodes();
    const auto& loadedNodes = loadedGraph.getNodes();
    ASSERT_EQ(loadedNodes.size(), origNodes.size());

    for (const auto& oNode : origNodes) {
        const Node* lNode = loadedGraph.getNode(oNode.id);
        ASSERT_NE(lNode, nullptr) << "Node " << oNode.id << " missing after load";
        EXPECT_EQ(lNode->id, oNode.id);
        EXPECT_EQ(lNode->name, oNode.name);
        EXPECT_EQ(lNode->selected_recipe_key, oNode.selected_recipe_key);
        EXPECT_EQ(lNode->machine_key, oNode.machine_key);
        EXPECT_EQ(lNode->params, oNode.params);
        EXPECT_DOUBLE_EQ(lNode->params.at("clock").asNumber(), oNode.params.at("clock").asNumber());
        EXPECT_DOUBLE_EQ(lNode->params.at("output_mult").asNumber(), oNode.params.at("output_mult").asNumber());
        EXPECT_EQ(lNode->input_ports, oNode.input_ports);
        EXPECT_EQ(lNode->output_ports, oNode.output_ports);

        // App-owned position verification (headless)
        const Vec2 loadedPos = lNode->position;
        if (oNode.id == n1) {
            EXPECT_FLOAT_EQ(loadedPos.x, pos1.x);
            EXPECT_FLOAT_EQ(loadedPos.y, pos1.y);
        } else if (oNode.id == n2) {
            EXPECT_FLOAT_EQ(loadedPos.x, pos2.x);
            EXPECT_FLOAT_EQ(loadedPos.y, pos2.y);
        } else if (oNode.id == n3) {
            EXPECT_FLOAT_EQ(loadedPos.x, pos3.x);
            EXPECT_FLOAT_EQ(loadedPos.y, pos3.y);
        } else if (oNode.id == n4) {
            EXPECT_FLOAT_EQ(loadedPos.x, pos4.x);
            EXPECT_FLOAT_EQ(loadedPos.y, pos4.y);
        } else if (oNode.id == n5) {
            EXPECT_FLOAT_EQ(loadedPos.x, pos5.x);
            EXPECT_FLOAT_EQ(loadedPos.y, pos5.y);
        } else if (oNode.id == n6) {
            EXPECT_FLOAT_EQ(loadedPos.x, pos6.x);
            EXPECT_FLOAT_EQ(loadedPos.y, pos6.y);
        } else if (oNode.id == n7) {
            EXPECT_FLOAT_EQ(loadedPos.x, pos7.x);
            EXPECT_FLOAT_EQ(loadedPos.y, pos7.y);
        } else if (oNode.id == n8) {
            EXPECT_FLOAT_EQ(loadedPos.x, pos8.x);
            EXPECT_FLOAT_EQ(loadedPos.y, pos8.y);
        }

        // Size is deterministically recomputed from computeNodeLayout()
        const NodeLayout expectedLayout = computeNodeLayout(
            *lNode, loadedGraph.getGameData(), NodeDensity::Default, loadedGraph.getNodeEval(lNode->id));
        EXPECT_EQ(lNode->size, expectedLayout.size);
        EXPECT_GT(lNode->size.x, 0.0f);
        EXPECT_GT(lNode->size.y, 0.0f);
    }

    // 2. Ports count and constraints
    const auto& origPorts = origGraph.getPorts();
    const auto& loadedPorts = loadedGraph.getPorts();
    ASSERT_EQ(loadedPorts.size(), origPorts.size());

    for (const auto& oPort : origPorts) {
        const Port* lPort = loadedGraph.getPort(oPort.id);
        ASSERT_NE(lPort, nullptr) << "Port " << oPort.id << " missing after load";
        EXPECT_EQ(lPort->id, oPort.id);
        EXPECT_EQ(lPort->node_id, oPort.node_id);
        EXPECT_EQ(lPort->slot_key, oPort.slot_key);
        EXPECT_EQ(lPort->resource_key, oPort.resource_key);
        EXPECT_DOUBLE_EQ(lPort->user_constraint, oPort.user_constraint);
    }

    // 3. Connections count and endpoints
    const auto& origConns = origGraph.getConnections();
    const auto& loadedConns = loadedGraph.getConnections();
    ASSERT_EQ(loadedConns.size(), origConns.size());

    for (const auto& oConn : origConns) {
        const Connection* lConn = loadedGraph.getConnection(oConn.id);
        ASSERT_NE(lConn, nullptr) << "Connection " << oConn.id << " missing after load";
        EXPECT_EQ(lConn->id, oConn.id);
        EXPECT_EQ(lConn->from_port, oConn.from_port);
        EXPECT_EQ(lConn->to_port, oConn.to_port);
        EXPECT_EQ(lConn->resource_key, oConn.resource_key);
        EXPECT_EQ(lConn->state, oConn.state);
    }

    // Cleanup
    std::error_code ec;
    std::filesystem::remove(tempPath, ec);
}

TEST_F(GoldenTest, ComputeNodeLayout_DeterministicAcrossDensitiesAndPorts) {
    FactoryGraph graph(satisfactoryGameData);
    uint64_t n = graph.addNode("Reinforced Iron Plate", "reinforced-iron-plate");
    const Node* node = graph.getNode(n);
    ASSERT_NE(node, nullptr);
    const auto* eval = graph.getNodeEval(n);

    const NodeLayout minimal  = computeNodeLayout(*node, graph.getGameData(), NodeDensity::Minimal, eval);
    const NodeLayout standard = computeNodeLayout(*node, graph.getGameData(), NodeDensity::Default, eval);
    const NodeLayout detailed = computeNodeLayout(*node, graph.getGameData(), NodeDensity::Detailed, eval);

    // Repeat call is bit-for-bit deterministic
    const NodeLayout standard2 = computeNodeLayout(*node, graph.getGameData(), NodeDensity::Default, eval);
    EXPECT_EQ(standard.size, standard2.size);
    EXPECT_EQ(standard.headerRect, standard2.headerRect);
    EXPECT_EQ(standard.inputPinRects, standard2.inputPinRects);
    EXPECT_EQ(standard.outputPinRects, standard2.outputPinRects);

    // Gutter & pin counts
    EXPECT_FLOAT_EQ(standard.outsideLabelGutter, NodeLayoutMetrics::kOutsideLabelGutter);
    EXPECT_GT(standard.outsideLabelGutter, 0.0f);
    EXPECT_EQ(minimal.inputPinRects.size(), 2u);
    EXPECT_EQ(minimal.outputPinRects.size(), 1u);
    EXPECT_EQ(standard.inputPinRects.size(), 2u);
    EXPECT_EQ(standard.outputPinRects.size(), 1u);
    EXPECT_EQ(detailed.inputPinRects.size(), 2u);
    EXPECT_EQ(detailed.outputPinRects.size(), 1u);

    // Density progression: Minimal < Default <= Detailed in height/width
    EXPECT_FALSE(minimal.showHeader);
    EXPECT_TRUE(standard.showHeader);
    EXPECT_TRUE(detailed.showHeader);
    EXPECT_FALSE(standard.showResourceNames);
    EXPECT_TRUE(detailed.showResourceNames);

    EXPECT_LT(minimal.size.y, standard.size.y);
    EXPECT_LT(standard.size.x, detailed.size.x);
    EXPECT_LE(standard.size.y, detailed.size.y);
}

// =============================================================================
// Task 2: Solver Goldens (7 Realistic Satisfactory Chains)
// =============================================================================

/**
 * Chain 1: Simple Linear Production — Iron Plates
 *
 * Topology: Miner Mk1 ("iron-ore") -> Smelter ("iron-ingot") -> Constructor ("iron-plate")
 * Target on iron-plate output: 20.0 items/min.
 *
 * Recipe data & Hand Calculations:
 *  - Display rate unit U = 60 s/min (canonical LP rates are per second).
 *  - Recipe "iron-plate" (Constructor, base speed = 1.0):
 *      Inputs: [3.0 iron-ingot], Outputs: [2.0 iron-plate], Time: 6.0 s.
 *      Target plate output = 20.0 items/min.
 *      Required ingot input = 20.0 * (3.0 / 2.0) = 30.0 items/min.
 *      input_per_machine = (3.0 / 6.0) * 1.0 * 60 * 1.0 = 30.0 ingot/min.
 *      machine_count = 30.0 / 30.0 = 1.0.
 *  - Recipe "iron-ingot" (Smelter, base speed = 1.0):
 *      Inputs: [1.0 iron-ore], Outputs: [1.0 iron-ingot], Time: 2.0 s.
 *      Output rate = 30.0 items/min.
 *      Required ore input = 30.0 * (1.0 / 1.0) = 30.0 items/min.
 *      input_per_machine = (1.0 / 2.0) * 1.0 * 60 * 1.0 = 30.0 ore/min.
 *      machine_count = 30.0 / 30.0 = 1.0.
 *  - Recipe "iron-ore" (Miner Mk1, base speed = 1.0, raw producer):
 *      Inputs: [], Outputs: [1.0 iron-ore], Time: 1.0 s.
 *      Output rate = 30.0 items/min.
 *      output_per_machine = (1.0 / 1.0) * 1.0 * 60 * 1.0 = 60.0 ore/min.
 *      machine_count = 30.0 / 60.0 = 0.5.
 */
TEST_F(GoldenTest, SolverGolden_Chain1_IronPlates_LinearProduction) {
    FactoryGraph graph(satisfactoryGameData);

    uint64_t n_miner = graph.addNode("Miner", "iron-ore");
    uint64_t n_smelter = graph.addNode("Smelter", "iron-ingot");
    uint64_t n_const = graph.addNode("Constructor", "iron-plate");

    Node* miner = graph.getNode(n_miner);
    Node* smelter = graph.getNode(n_smelter);
    Node* plate_const = graph.getNode(n_const);
    ASSERT_NE(miner, nullptr);
    ASSERT_NE(smelter, nullptr);
    ASSERT_NE(plate_const, nullptr);

    uint64_t c1 = graph.addConnection(miner->output_ports[0], smelter->input_ports[0]);
    uint64_t c2 = graph.addConnection(smelter->output_ports[0], plate_const->input_ports[0]);
    ASSERT_NE(c1, (uint64_t)-1);
    ASSERT_NE(c2, (uint64_t)-1);

    // Target 20.0 plates/min
    setConstraintPerMin(graph, plate_const->output_ports[0], 20.0);

    FactorySolver solver;
    auto result = solver.solve(graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // Port rate assertions (in items/min)
    EXPECT_NEAR(portRatePerMin(graph, plate_const->output_ports[0]), 20.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, plate_const->input_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, smelter->output_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, smelter->input_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, miner->output_ports[0]), 30.0, 0.001);

    // Machine count assertions
    EXPECT_NEAR(plate_const->machine_count, 1.0, 0.001);
    EXPECT_NEAR(smelter->machine_count, 1.0, 0.001);
    EXPECT_NEAR(miner->machine_count, 0.5, 0.001);

    // Connection flow assertions
    EXPECT_NEAR(connRatePerMin(graph, c1), 30.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c2), 30.0, 0.001);

    // Excess rate assertions (all zero)
    EXPECT_NEAR(portExcessPerMin(graph, miner->output_ports[0]), 0.0, 0.001);
    EXPECT_NEAR(portExcessPerMin(graph, smelter->output_ports[0]), 0.0, 0.001);
}

/**
 * Chain 2: Multi-Input Fan-In Assembly — Reinforced Iron Plates
 *
 * Topology:
 *   Miner ("iron-ore") -> Smelter ("iron-ingot") ->
 *     Branch A: Constructor ("iron-plate")
 *     Branch B: Constructor ("iron-rod") -> Constructor ("screw")
 *   Both branches feed into: Assembler ("reinforced-iron-plate").
 * Target on reinforced-iron-plate output: 10.0 items/min.
 *
 * Recipe data & Hand Calculations:
 *  - Recipe "reinforced-iron-plate" (Assembler, speed = 1.0):
 *      Inputs: [6.0 iron-plate, 12.0 screw], Outputs: [1.0 reinforced-iron-plate], Time: 12.0 s.
 *      Target RFP output = 10.0 / min.
 *      Required iron-plate input = 10.0 * 6.0 = 60.0 / min.
 *      Required screw input = 10.0 * 12.0 = 120.0 / min.
 *      input_per_machine = (6.0 / 12.0) * 1.0 * 60 = 30.0 plate/min.
 *      machine_count = 60.0 / 30.0 = 2.0.
 *  - Recipe "iron-plate" (Constructor, speed = 1.0):
 *      Inputs: [3.0 iron-ingot], Outputs: [2.0 iron-plate], Time: 6.0 s.
 *      Output = 60.0 / min.
 *      Required ingot = 60.0 * (3.0 / 2.0) = 90.0 / min.
 *      input_per_machine = (3.0 / 6.0) * 60 = 30.0 ingot/min.
 *      machine_count = 90.0 / 30.0 = 3.0.
 *  - Recipe "screw" (Constructor, speed = 1.0):
 *      Inputs: [1.0 iron-rod], Outputs: [4.0 screw], Time: 6.0 s.
 *      Output = 120.0 / min.
 *      Required rod = 120.0 * (1.0 / 4.0) = 30.0 / min.
 *      input_per_machine = (1.0 / 6.0) * 60 = 10.0 rod/min.
 *      machine_count = 30.0 / 10.0 = 3.0.
 *  - Recipe "iron-rod" (Constructor, speed = 1.0):
 *      Inputs: [1.0 iron-ingot], Outputs: [1.0 iron-rod], Time: 4.0 s.
 *      Output = 30.0 / min.
 *      Required ingot = 30.0 * (1.0 / 1.0) = 30.0 / min.
 *      input_per_machine = (1.0 / 4.0) * 60 = 15.0 ingot/min.
 *      machine_count = 30.0 / 15.0 = 2.0.
 *  - Recipe "iron-ingot" (Smelter, speed = 1.0):
 *      Inputs: [1.0 iron-ore], Outputs: [1.0 iron-ingot], Time: 2.0 s.
 *      Total ingot output = 90.0 (plates) + 30.0 (rods) = 120.0 / min.
 *      Required ore input = 120.0 / min.
 *      input_per_machine = (1.0 / 2.0) * 60 = 30.0 ore/min.
 *      machine_count = 120.0 / 30.0 = 4.0.
 *  - Recipe "iron-ore" (Miner Mk1, speed = 1.0):
 *      Output = 120.0 / min.
 *      output_per_machine = (1.0 / 1.0) * 60 = 60.0 ore/min.
 *      machine_count = 120.0 / 60.0 = 2.0.
 */
TEST_F(GoldenTest, SolverGolden_Chain2_ReinforcedIronPlates_MultiInputFanIn) {
    FactoryGraph graph(satisfactoryGameData);

    uint64_t n_miner = graph.addNode("Miner", "iron-ore");
    uint64_t n_smelter = graph.addNode("Smelter", "iron-ingot");
    uint64_t n_plate_const = graph.addNode("Plate Constructor", "iron-plate");
    uint64_t n_rod_const = graph.addNode("Rod Constructor", "iron-rod");
    uint64_t n_screw_const = graph.addNode("Screw Constructor", "screw");
    uint64_t n_assembler = graph.addNode("Assembler", "reinforced-iron-plate");

    Node* miner = graph.getNode(n_miner);
    Node* smelter = graph.getNode(n_smelter);
    Node* plate_const = graph.getNode(n_plate_const);
    Node* rod_const = graph.getNode(n_rod_const);
    Node* screw_const = graph.getNode(n_screw_const);
    Node* assembler = graph.getNode(n_assembler);

    // Wiring
    uint64_t c_mine_smelt = graph.addConnection(miner->output_ports[0], smelter->input_ports[0]);
    uint64_t c_smelt_plate = graph.addConnection(smelter->output_ports[0], plate_const->input_ports[0]);
    uint64_t c_smelt_rod = graph.addConnection(smelter->output_ports[0], rod_const->input_ports[0]);
    uint64_t c_plate_asm = graph.addConnection(plate_const->output_ports[0], assembler->input_ports[0]);
    uint64_t c_rod_screw = graph.addConnection(rod_const->output_ports[0], screw_const->input_ports[0]);
    uint64_t c_screw_asm = graph.addConnection(screw_const->output_ports[0], assembler->input_ports[1]);

    // Target 10.0 reinforced iron plates/min
    setConstraintPerMin(graph, assembler->output_ports[0], 10.0);

    FactorySolver solver;
    auto result = solver.solve(graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // Port rates
    EXPECT_NEAR(portRatePerMin(graph, assembler->output_ports[0]), 10.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, assembler->input_ports[0]), 60.0, 0.001);  // iron-plate
    EXPECT_NEAR(portRatePerMin(graph, assembler->input_ports[1]), 120.0, 0.001); // screw
    EXPECT_NEAR(portRatePerMin(graph, screw_const->output_ports[0]), 120.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, screw_const->input_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, rod_const->output_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, rod_const->input_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, plate_const->output_ports[0]), 60.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, plate_const->input_ports[0]), 90.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, smelter->output_ports[0]), 120.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, smelter->input_ports[0]), 120.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, miner->output_ports[0]), 120.0, 0.001);

    // Machine counts
    EXPECT_NEAR(assembler->machine_count, 2.0, 0.001);
    EXPECT_NEAR(plate_const->machine_count, 3.0, 0.001);
    EXPECT_NEAR(rod_const->machine_count, 2.0, 0.001);
    EXPECT_NEAR(screw_const->machine_count, 3.0, 0.001);
    EXPECT_NEAR(smelter->machine_count, 4.0, 0.001);
    EXPECT_NEAR(miner->machine_count, 2.0, 0.001);

    // Connection flow rates
    EXPECT_NEAR(connRatePerMin(graph, c_mine_smelt), 120.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_smelt_plate), 90.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_smelt_rod), 30.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_plate_asm), 60.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_rod_screw), 30.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_screw_asm), 120.0, 0.001);
}

/**
 * Chain 3: Byproduct Production & Routing with Unconsumed Excess
 *
 * Topology:
 *   Oil Extractor ("crude-oil") -> Plastic Refinery ("plastic": out0 plastic, out1 heavy-oil-residue)
 *   Byproduct heavy-oil-residue wire connects to Residual Fuel Refinery ("residual-fuel": in heavy-oil-residue, out fuel).
 * Constraints:
 *   - Target on plastic output: 60.0 / min.
 *   - Target on fuel output: 10.0 / min.
 *
 * Recipe data & Hand Calculations:
 *  - Recipe "plastic" (Refinery, speed = 1.0):
 *      Inputs: [3.0 crude-oil], Outputs: [2.0 plastic, 1.0 heavy-oil-residue], Time: 6.0 s.
 *      Target plastic output = 60.0 / min.
 *      Required crude-oil input = 60.0 * (3.0 / 2.0) = 90.0 / min.
 *      Byproduct heavy-oil-residue output = 60.0 * (1.0 / 2.0) = 30.0 / min.
 *      input_per_machine = (3.0 / 6.0) * 1.0 * 60 = 30.0 crude/min.
 *      machine_count = 90.0 / 30.0 = 3.0.
 *  - Recipe "residual-fuel" (Refinery, speed = 1.0):
 *      Inputs: [6.0 heavy-oil-residue], Outputs: [4.0 fuel], Time: 6.0 s.
 *      Target fuel output = 10.0 / min.
 *      Required heavy-oil-residue input = 10.0 * (6.0 / 4.0) = 15.0 / min.
 *      input_per_machine = (6.0 / 6.0) * 1.0 * 60 = 60.0 hor/min.
 *      machine_count = 15.0 / 60.0 = 0.25.
 *  - Excess Byproduct on Plastic Refinery out[1] ("heavy-oil-residue"):
 *      Total produced = 30.0 / min.
 *      Traversing connection to Fuel Refinery = 15.0 / min.
 *      Unconsumed excess Ep = 30.0 - 15.0 = 15.0 / min.
 *  - Recipe "crude-oil" (Resource Well / Oil Extractor, speed = 1.0):
 *      Output = 90.0 / min.
 *      output_per_machine = (1.0 / 1.0) * 60 = 60.0 crude/min.
 *      machine_count = 90.0 / 60.0 = 1.5.
 */
TEST_F(GoldenTest, SolverGolden_Chain3_OilRefining_ByproductAndExcess) {
    FactoryGraph graph(satisfactoryGameData);

    uint64_t n_oil = graph.addNode("Oil Extractor", "crude-oil");
    uint64_t n_plastic = graph.addNode("Plastic Refinery", "plastic");
    uint64_t n_fuel = graph.addNode("Fuel Refinery", "residual-fuel");

    Node* oil = graph.getNode(n_oil);
    Node* plastic = graph.getNode(n_plastic);
    Node* fuel = graph.getNode(n_fuel);
    ASSERT_NE(oil, nullptr);
    ASSERT_NE(plastic, nullptr);
    ASSERT_NE(fuel, nullptr);

    // plastic->output_ports[0] is "plastic", plastic->output_ports[1] is "heavy-oil-residue"
    uint64_t c_oil = graph.addConnection(oil->output_ports[0], plastic->input_ports[0]);
    uint64_t c_hor = graph.addConnection(plastic->output_ports[1], fuel->input_ports[0]);
    ASSERT_NE(c_oil, (uint64_t)-1);
    ASSERT_NE(c_hor, (uint64_t)-1);

    setConstraintPerMin(graph, plastic->output_ports[0], 60.0);
    setConstraintPerMin(graph, fuel->output_ports[0], 10.0);

    FactorySolver solver;
    auto result = solver.solve(graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // Port rates
    EXPECT_NEAR(portRatePerMin(graph, plastic->output_ports[0]), 60.0, 0.001); // plastic
    EXPECT_NEAR(portRatePerMin(graph, plastic->output_ports[1]), 30.0, 0.001); // heavy-oil-residue
    EXPECT_NEAR(portRatePerMin(graph, plastic->input_ports[0]), 90.0, 0.001);  // crude-oil
    EXPECT_NEAR(portRatePerMin(graph, fuel->output_ports[0]), 10.0, 0.001);    // fuel
    EXPECT_NEAR(portRatePerMin(graph, fuel->input_ports[0]), 15.0, 0.001);     // heavy-oil-residue
    EXPECT_NEAR(portRatePerMin(graph, oil->output_ports[0]), 90.0, 0.001);

    // Excess rate on heavy-oil-residue port
    EXPECT_NEAR(portExcessPerMin(graph, plastic->output_ports[1]), 15.0, 0.001);
    EXPECT_NEAR(portExcessPerMin(graph, plastic->output_ports[0]), 0.0, 0.001);

    // Machine counts
    EXPECT_NEAR(plastic->machine_count, 3.0, 0.001);
    EXPECT_NEAR(fuel->machine_count, 0.25, 0.001);
    EXPECT_NEAR(oil->machine_count, 1.5, 0.001);

    // Connection rates
    EXPECT_NEAR(connRatePerMin(graph, c_oil), 90.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_hor), 15.0, 0.001);
}

/**
 * Chain 4: Split & Merge with Fair Branch Balancing
 *
 * Topology:
 *   1 Miner ("iron-ore") splits to 2 identical Smelters (A and B, "iron-ingot").
 *   Both smelters merge into 1 Constructor ("iron-plate").
 *   Target on Constructor output: 20.0 Iron Plate / min.
 *
 * Recipe data & Hand Calculations:
 *  - Constructor ("iron-plate"):
 *      Target = 20.0 / min.
 *      Required ingot input = 20.0 * (3.0 / 2.0) = 30.0 / min.
 *      machine_count = 30.0 / 30.0 = 1.0.
 *  - Fair branch balancing (Phase 3 objective 1e-4 * (hi - lo)):
 *      Because Smelter A and Smelter B are identical with symmetrical topologies,
 *      Phase 3 penalizes branch differences, forcing:
 *        Smelter A -> Constructor = 15.0 / min.
 *        Smelter B -> Constructor = 15.0 / min.
 *        Miner -> Smelter A = 15.0 / min.
 *        Miner -> Smelter B = 15.0 / min.
 *  - Smelter A & B:
 *      Output = 15.0 / min, Input = 15.0 / min.
 *      machine_count = 15.0 / 30.0 = 0.5 each.
 *  - Miner:
 *      Output = 30.0 / min.
 *      machine_count = 30.0 / 60.0 = 0.5.
 */
TEST_F(GoldenTest, SolverGolden_Chain4_SplitAndMerge_FairBalancing) {
    FactoryGraph graph(satisfactoryGameData);

    uint64_t n_miner = graph.addNode("Miner", "iron-ore");
    uint64_t n_smelter_a = graph.addNode("Smelter A", "iron-ingot");
    uint64_t n_smelter_b = graph.addNode("Smelter B", "iron-ingot");
    uint64_t n_const = graph.addNode("Constructor", "iron-plate");

    Node* miner = graph.getNode(n_miner);
    Node* smelter_a = graph.getNode(n_smelter_a);
    Node* smelter_b = graph.getNode(n_smelter_b);
    Node* plate_const = graph.getNode(n_const);

    // Split from miner
    uint64_t c_split_a = graph.addConnection(miner->output_ports[0], smelter_a->input_ports[0]);
    uint64_t c_split_b = graph.addConnection(miner->output_ports[0], smelter_b->input_ports[0]);

    // Merge into constructor
    uint64_t c_merge_a = graph.addConnection(smelter_a->output_ports[0], plate_const->input_ports[0]);
    uint64_t c_merge_b = graph.addConnection(smelter_b->output_ports[0], plate_const->input_ports[0]);

    // Demand 20.0 plates/min
    setConstraintPerMin(graph, plate_const->output_ports[0], 20.0);

    FactorySolver solver;
    auto result = solver.solve(graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // Constructor rates & machines
    EXPECT_NEAR(portRatePerMin(graph, plate_const->output_ports[0]), 20.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, plate_const->input_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(plate_const->machine_count, 1.0, 0.001);

    // Symmetrical split and merge branch flow rates
    EXPECT_NEAR(connRatePerMin(graph, c_split_a), 15.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_split_b), 15.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_merge_a), 15.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_merge_b), 15.0, 0.001);

    // Smelter rates & machine counts
    EXPECT_NEAR(portRatePerMin(graph, smelter_a->output_ports[0]), 15.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, smelter_a->input_ports[0]), 15.0, 0.001);
    EXPECT_NEAR(smelter_a->machine_count, 0.5, 0.001);

    EXPECT_NEAR(portRatePerMin(graph, smelter_b->output_ports[0]), 15.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, smelter_b->input_ports[0]), 15.0, 0.001);
    EXPECT_NEAR(smelter_b->machine_count, 0.5, 0.001);

    // Miner rates & machine count
    EXPECT_NEAR(portRatePerMin(graph, miner->output_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(miner->machine_count, 0.5, 0.001);
}

/**
 * Chain 5: Constrained Middle Stage (Bottleneck / Capacity Limit Propagation)
 *
 * Topology: Miner -> Smelter -> Constructor ("iron-plate").
 * Downstream Constructor wants TARGET = 40.0 Iron Plate / min (demanding 60.0 ingot).
 * Smelter input port has LIMIT = 30.0 Iron Ore / min.
 *
 * Recipe data & Hand Calculations:
 *  - Smelter input is bounded by user_constraint <= 30.0 / min.
 *  - Ingot output cannot exceed 30.0 / min (1:1 recipe).
 *  - Plate Constructor takes 1.5 ingot per plate:
 *      Maximum plate output = 30.0 / 1.5 = 20.0 plates/min.
 *      Saturation S = 20.0 / 40.0 = 0.5.
 *  - Machine counts:
 *      Constructor: 30.0 / 30.0 = 1.0.
 *      Smelter: 30.0 / 30.0 = 1.0.
 *      Miner: 30.0 / 60.0 = 0.5.
 */
TEST_F(GoldenTest, SolverGolden_Chain5_ConstrainedMiddleStage_BottleneckPropagation) {
    FactoryGraph graph(satisfactoryGameData);

    uint64_t n_miner = graph.addNode("Miner", "iron-ore");
    uint64_t n_smelter = graph.addNode("Smelter", "iron-ingot");
    uint64_t n_const = graph.addNode("Constructor", "iron-plate");

    Node* miner = graph.getNode(n_miner);
    Node* smelter = graph.getNode(n_smelter);
    Node* plate_const = graph.getNode(n_const);

    uint64_t c1 = graph.addConnection(miner->output_ports[0], smelter->input_ports[0]);
    uint64_t c2 = graph.addConnection(smelter->output_ports[0], plate_const->input_ports[0]);
    ASSERT_NE(c1, (uint64_t)-1);
    ASSERT_NE(c2, (uint64_t)-1);

    // Middle stage capacity limit: Smelter input <= 30.0 / min
    setConstraintPerMin(graph, smelter->input_ports[0], 30.0);

    // High downstream target demand: 40.0 plates/min
    setConstraintPerMin(graph, plate_const->output_ports[0], 40.0);

    FactorySolver solver;
    auto result = solver.solve(graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // Throughput throttled by the 30.0 ingot bottleneck
    EXPECT_NEAR(portRatePerMin(graph, plate_const->output_ports[0]), 20.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, plate_const->input_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, smelter->output_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, smelter->input_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, miner->output_ports[0]), 30.0, 0.001);

    EXPECT_NEAR(plate_const->machine_count, 1.0, 0.001);
    EXPECT_NEAR(smelter->machine_count, 1.0, 0.001);
    EXPECT_NEAR(miner->machine_count, 0.5, 0.001);

    EXPECT_NEAR(connRatePerMin(graph, c1), 30.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c2), 30.0, 0.001);
}

/**
 * Chain 6: Overclocking, Somersloop Multiplier, and Disabled (0% Clock) Node
 *
 * Topology:
 *   - Miner ("iron-ore"): clock = 150.0% (overclocked).
 *   - Smelter ("iron-ingot"): output_mult = 200.0% (Somersloop doubling).
 *   - Constructor Active ("iron-plate"): clock = 100%, output_mult = 100%, Target = 20.0 plate/min.
 *   - Constructor Disabled ("iron-plate"): clock = 0.0% (disabled node).
 *     Connected to Smelter output in parallel with Active Constructor.
 *
 * Recipe data & Hand Calculations:
 *  - Disabled Constructor:
 *      clock <= 0.0 locks all ports inactive and forces all port rates to 0.0.
 *      machine_count = 0.0.
 *      Incoming connection flow = 0.0.
 *  - Active Constructor:
 *      Target plate output = 20.0 / min.
 *      Required ingot input = 20.0 * 1.5 = 30.0 / min.
 *      machine_count = 30.0 / 30.0 = 1.0.
 *  - Smelter (output_mult = 200.0%):
 *      Total ingot output = 30.0 / min.
 *      Recipe ratio with Somersloop:
 *        R_in * (recipe_out * output_mult / 100) = R_out * recipe_in
 *        R_in * (1.0 * 2.0) = R_out * 1.0  ==>  R_in = 30.0 / 2.0 = 15.0 ore/min!
 *      Smelter machine count:
 *        input_per_machine = (1.0 / 2.0) * 1.0 * 60 * (100 / 100) = 30.0 ore/min.
 *        machine_count = 15.0 / 30.0 = 0.5.
 *  - Miner (clock = 150.0%):
 *      Output rate = 15.0 ore/min.
 *      Miner machine count:
 *        output_per_machine = (1.0 / 1.0) * 1.0 * 60 * (150.0 / 100.0) = 90.0 ore/min.
 *        machine_count = 15.0 / 90.0 = 1/6 ~= 0.1666667.
 */
TEST_F(GoldenTest, SolverGolden_Chain6_OverclockSomersloopAndDisabledNode) {
    FactoryGraph graph(satisfactoryGameData);

    uint64_t n_miner = graph.addNode("Miner", "iron-ore");
    uint64_t n_smelter = graph.addNode("Smelter", "iron-ingot");
    uint64_t n_active = graph.addNode("Active Constructor", "iron-plate");
    uint64_t n_disabled = graph.addNode("Disabled Constructor", "iron-plate");

    Node* miner = graph.getNode(n_miner);
    Node* smelter = graph.getNode(n_smelter);
    Node* active = graph.getNode(n_active);
    Node* disabled = graph.getNode(n_disabled);

    uint64_t c_mine = graph.addConnection(miner->output_ports[0], smelter->input_ports[0]);
    uint64_t c_active = graph.addConnection(smelter->output_ports[0], active->input_ports[0]);
    uint64_t c_disabled = graph.addConnection(smelter->output_ports[0], disabled->input_ports[0]);
    ASSERT_NE(c_mine, (uint64_t)-1);
    ASSERT_NE(c_active, (uint64_t)-1);
    ASSERT_NE(c_disabled, (uint64_t)-1);

    setClock(graph, n_miner, 150.0);
    setOutputMult(graph, n_smelter, 200.0);
    setClock(graph, n_disabled, 0.0);

    setConstraintPerMin(graph, active->output_ports[0], 20.0);

    FactorySolver solver;
    auto result = solver.solve(graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // Disabled node rates and machine count are strictly zero
    EXPECT_NEAR(portRatePerMin(graph, disabled->input_ports[0]), 0.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, disabled->output_ports[0]), 0.0, 0.001);
    EXPECT_NEAR(disabled->machine_count, 0.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_disabled), 0.0, 0.001);

    // Active constructor
    EXPECT_NEAR(portRatePerMin(graph, active->output_ports[0]), 20.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, active->input_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(active->machine_count, 1.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_active), 30.0, 0.001);

    // Smelter with 200% production multiplier takes half the ore (15.0 ore -> 30.0 ingot)
    EXPECT_NEAR(portRatePerMin(graph, smelter->output_ports[0]), 30.0, 0.001);
    EXPECT_NEAR(portRatePerMin(graph, smelter->input_ports[0]), 15.0, 0.001);
    EXPECT_NEAR(smelter->machine_count, 0.5, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_mine), 15.0, 0.001);

    // Miner at 150% clock speed
    EXPECT_NEAR(portRatePerMin(graph, miner->output_ports[0]), 15.0, 0.001);
    EXPECT_NEAR(miner->machine_count, 15.0 / 90.0, 0.001); // 1/6
}

/**
 * Chain 7: Complex Closed-Loop Byproduct Recycling — Aluminum Production with Water Loop
 *
 * Topology:
 *   - Bauxite Miner ("bauxite") -> Alumina Refinery (in0: bauxite)
 *   - Fresh Water Extractor ("water") -> Alumina Refinery (in1: water)
 *   - Coal Miner ("coal") -> Scrap Refinery (in1: coal)
 *   - Alumina Refinery (out0: alumina-solution) -> Scrap Refinery (in0: alumina-solution)
 *   - Scrap Refinery (out1: byproduct water) -> Alumina Refinery (in1: water) [RECYCLED FEEDBACK LOOP!]
 * Target: 360.0 Aluminum Scrap / min on Scrap Refinery out0.
 *
 * Recipe data & Hand Calculations:
 *  - Recipe "aluminum-scrap" (Refinery, speed = 1.0):
 *      Inputs: [4.0 alumina-solution, 2.0 coal], Outputs: [6.0 aluminum-scrap, 2.0 water], Time: 1.0 s.
 *      Target scrap rate = 360.0 / min.
 *      Required alumina-solution = 360.0 * (4.0 / 6.0) = 240.0 / min.
 *      Required coal = 360.0 * (2.0 / 6.0) = 120.0 / min.
 *      Byproduct water produced = 360.0 * (2.0 / 6.0) = 120.0 / min.
 *      input_per_machine = (4.0 / 1.0) * 1.0 * 60 = 240.0 alumina/min.
 *      machine_count = 240.0 / 240.0 = 1.0.
 *  - Recipe "alumina-solution" (Refinery, speed = 1.0):
 *      Inputs: [12.0 bauxite, 18.0 water], Outputs: [12.0 alumina-solution, 5.0 silica], Time: 6.0 s.
 *      Alumina-solution output = 240.0 / min.
 *      Required bauxite = 240.0 * (12.0 / 12.0) = 240.0 / min.
 *      Total water needed = 240.0 * (18.0 / 12.0) = 360.0 / min.
 *      Silica byproduct produced = 240.0 * (5.0 / 12.0) = 100.0 / min.
 *      input_per_machine = (12.0 / 6.0) * 1.0 * 60 = 120.0 bauxite/min.
 *      machine_count = 240.0 / 120.0 = 2.0.
 *  - Water conservation at Alumina Refinery in[1]:
 *      Total water needed = 360.0 / min.
 *      Recycled water from Scrap Refinery out[1] = 120.0 / min (prioritized to eliminate excess Ep waste).
 *      Fresh water needed from Water Extractor = 360.0 - 120.0 = 240.0 / min.
 *  - Fresh Water Extractor (speed = 1.0):
 *      Output = 240.0 / min.
 *      output_per_machine = (1.0 / 1.0) * 60 = 60.0 water/min.
 *      machine_count = 240.0 / 60.0 = 4.0.
 *  - Bauxite Miner (Miner Mk1, speed = 1.0):
 *      Output = 240.0 / min.
 *      output_per_machine = 60.0 ore/min.
 *      machine_count = 240.0 / 60.0 = 4.0.
 *  - Coal Miner (Miner Mk1, speed = 1.0):
 *      Output = 120.0 / min.
 *      output_per_machine = 60.0 coal/min.
 *      machine_count = 120.0 / 60.0 = 2.0.
 */
TEST_F(GoldenTest, SolverGolden_Chain7_Aluminum_ClosedLoopWaterRecycling) {
    FactoryGraph graph(satisfactoryGameData);

    uint64_t n_bauxite_miner = graph.addNode("Bauxite Miner", "bauxite");
    uint64_t n_water_ext = graph.addNode("Water Extractor", "water");
    uint64_t n_coal_miner = graph.addNode("Coal Miner", "coal");
    uint64_t n_alumina_ref = graph.addNode("Alumina Refinery", "alumina-solution");
    uint64_t n_scrap_ref = graph.addNode("Scrap Refinery", "aluminum-scrap");

    Node* bauxite_miner = graph.getNode(n_bauxite_miner);
    Node* water_ext = graph.getNode(n_water_ext);
    Node* coal_miner = graph.getNode(n_coal_miner);
    Node* alumina_ref = graph.getNode(n_alumina_ref);
    Node* scrap_ref = graph.getNode(n_scrap_ref);

    // alumina_ref: in[0] is bauxite, in[1] is water; out[0] is alumina-solution, out[1] is silica
    // scrap_ref: in[0] is alumina-solution, in[1] is coal; out[0] is aluminum-scrap, out[1] is water
    uint64_t c_bauxite = graph.addConnection(bauxite_miner->output_ports[0], alumina_ref->input_ports[0]);
    uint64_t c_fresh_water = graph.addConnection(water_ext->output_ports[0], alumina_ref->input_ports[1]);
    uint64_t c_alumina = graph.addConnection(alumina_ref->output_ports[0], scrap_ref->input_ports[0]);
    uint64_t c_coal = graph.addConnection(coal_miner->output_ports[0], scrap_ref->input_ports[1]);

    // Recycled water feedback loop: scrap_ref out[1] -> alumina_ref in[1]
    uint64_t c_recycled_water = graph.addConnection(scrap_ref->output_ports[1], alumina_ref->input_ports[1]);

    ASSERT_NE(c_bauxite, (uint64_t)-1);
    ASSERT_NE(c_fresh_water, (uint64_t)-1);
    ASSERT_NE(c_alumina, (uint64_t)-1);
    ASSERT_NE(c_coal, (uint64_t)-1);
    ASSERT_NE(c_recycled_water, (uint64_t)-1);

    // Target 360.0 aluminum scrap / min
    setConstraintPerMin(graph, scrap_ref->output_ports[0], 360.0);

    FactorySolver solver;
    auto result = solver.solve(graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // Scrap refinery rates
    EXPECT_NEAR(portRatePerMin(graph, scrap_ref->output_ports[0]), 360.0, 0.001); // scrap
    EXPECT_NEAR(portRatePerMin(graph, scrap_ref->output_ports[1]), 120.0, 0.001); // byproduct water
    EXPECT_NEAR(portRatePerMin(graph, scrap_ref->input_ports[0]), 240.0, 0.001);  // alumina-solution
    EXPECT_NEAR(portRatePerMin(graph, scrap_ref->input_ports[1]), 120.0, 0.001);  // coal
    EXPECT_NEAR(scrap_ref->machine_count, 1.0, 0.001);

    // Alumina refinery rates
    EXPECT_NEAR(portRatePerMin(graph, alumina_ref->output_ports[0]), 240.0, 0.001); // alumina-solution
    EXPECT_NEAR(portRatePerMin(graph, alumina_ref->output_ports[1]), 100.0, 0.001); // byproduct silica
    EXPECT_NEAR(portRatePerMin(graph, alumina_ref->input_ports[0]), 240.0, 0.001);  // bauxite
    EXPECT_NEAR(portRatePerMin(graph, alumina_ref->input_ports[1]), 360.0, 0.001);  // total water
    EXPECT_NEAR(alumina_ref->machine_count, 2.0, 0.001);

    // Water flow rates: recycled vs fresh
    EXPECT_NEAR(connRatePerMin(graph, c_recycled_water), 120.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_fresh_water), 240.0, 0.001);
    EXPECT_NEAR(portExcessPerMin(graph, scrap_ref->output_ports[1]), 0.0, 0.001); // 100% recycled

    // Upstream raw producers
    EXPECT_NEAR(portRatePerMin(graph, water_ext->output_ports[0]), 240.0, 0.001);
    EXPECT_NEAR(water_ext->machine_count, 4.0, 0.001);

    EXPECT_NEAR(portRatePerMin(graph, bauxite_miner->output_ports[0]), 240.0, 0.001);
    EXPECT_NEAR(bauxite_miner->machine_count, 4.0, 0.001);

    EXPECT_NEAR(portRatePerMin(graph, coal_miner->output_ports[0]), 120.0, 0.001);
    EXPECT_NEAR(coal_miner->machine_count, 2.0, 0.001);

    EXPECT_NEAR(connRatePerMin(graph, c_bauxite), 240.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_coal), 120.0, 0.001);
    EXPECT_NEAR(connRatePerMin(graph, c_alumina), 240.0, 0.001);
}

// =============================================================================
// Subgraphs Task S.1: Additive .fpp v2 Persistence, Backward Compatibility & Recovery
// =============================================================================

TEST_F(GoldenTest, ProjectRoundTrip_SubgraphsNestedPortalsCamerasCrossingWaypoints) {
    FactoryGraph orig(satisfactoryGameData);

    // Hierarchy: Root -> Outer -> Inner, plus sibling Empty
    const uint64_t sgOuter = orig.addSubgraph("Iron Works", kRootSubgraphId, Vec2{320.0f, 140.0f});
    const uint64_t sgInner = orig.addSubgraph("Stamping", sgOuter, Vec2{80.0f, -60.0f});
    const uint64_t sgEmpty = orig.addSubgraph("Reserved", kRootSubgraphId, Vec2{700.0f, 50.0f});

    ASSERT_TRUE(orig.setSubgraphAccentColor(sgOuter, "teal"));
    ASSERT_TRUE(orig.setSubgraphIcon(sgOuter, SubgraphIconSpec{SubgraphIconKind::Resource, "iron-plate"}));
    ASSERT_TRUE(orig.setSubgraphHideUnwiredPins(sgOuter, true));
    ASSERT_TRUE(orig.setSubgraphCamera(sgOuter, SubgraphCamera{Vec2{-120.0f, -40.0f}, 0.85f, true}));

    ASSERT_TRUE(orig.setSubgraphAccentColor(sgInner, "#AA44CC"));
    ASSERT_TRUE(orig.setSubgraphIcon(sgInner, SubgraphIconSpec{SubgraphIconKind::Machine, "constructor"}));
    ASSERT_TRUE(orig.setSubgraphMuted(sgInner, false));
    ASSERT_TRUE(orig.setSubgraphCamera(sgInner, SubgraphCamera{Vec2{15.5f, 25.0f}, 1.25f, true}));

    ASSERT_TRUE(orig.setSubgraphMuted(sgEmpty, true));
    // sgEmpty camera remains initialized = false to verify omission & round-trip of uninitialized camera

    // Nodes across Root, Outer, Inner (including virtual terminals inside a subgraph)
    const uint64_t nMiner = orig.addNode("Root Miner", "iron-ore");
    const uint64_t nSmelter = orig.addNode("Outer Smelter", "iron-ingot");
    const uint64_t nPlate = orig.addNode("Inner Plate", "iron-plate");
    const uint64_t nSink = orig.addVirtualNode(NodeKind::ResourceSink, "iron-plate", "Plate Export");

    ASSERT_TRUE(orig.setNodeSubgraph(nSmelter, sgOuter));
    ASSERT_TRUE(orig.setNodeSubgraph(nPlate, sgInner));
    ASSERT_TRUE(orig.setNodeSubgraph(nSink, sgOuter));

    const uint64_t pMinerOut = orig.getNode(nMiner)->output_ports[0];
    const uint64_t pSmelterIn = orig.getNode(nSmelter)->input_ports[0];
    const uint64_t pSmelterOut = orig.getNode(nSmelter)->output_ports[0];
    const uint64_t pPlateIn = orig.getNode(nPlate)->input_ports[0];
    const uint64_t pPlateOut = orig.getNode(nPlate)->output_ports[0];
    const uint64_t pSinkIn = orig.getNode(nSink)->input_ports[0];

    ASSERT_NE(orig.addConnection(pMinerOut, pSmelterIn), static_cast<uint64_t>(-1));
    ASSERT_NE(orig.addConnection(pSmelterOut, pPlateIn), static_cast<uint64_t>(-1));
    ASSERT_NE(orig.addConnection(pPlateOut, pSinkIn), static_cast<uint64_t>(-1));
    setConstraintPerMin(orig, pSinkIn, 40.0);

    // Saved portal positions on Outer and Inner
    ASSERT_TRUE(orig.setSubgraphPortalPosition(sgOuter, pMinerOut, Vec2{-260.0f, 12.0f}));
    ASSERT_TRUE(orig.setSubgraphPortalPosition(sgInner, pSmelterOut, Vec2{-210.0f, -15.0f}));
    ASSERT_TRUE(orig.setSubgraphPortalPosition(sgInner, pSinkIn, Vec2{240.0f, 30.0f}));

    // Per-canvas crossing waypoints on Root, Outer, and Inner
    const CrossingWaypointKey cwRoot{
        kRootSubgraphId,
        VisualEndpointKey{VisualEndpointKind::RealPort, pMinerOut, "", true},
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgOuter, "iron-ore", false}
    };
    const CrossingWaypointKey cwOuter{
        sgOuter,
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgInner, "iron-plate", true},
        VisualEndpointKey{VisualEndpointKind::RealPort, pSinkIn, "", false}
    };
    const CrossingWaypointKey cwInner{
        sgInner,
        VisualEndpointKey{VisualEndpointKind::BoundaryPortal, pSmelterOut, "", true},
        VisualEndpointKey{VisualEndpointKind::RealPort, pPlateIn, "", false}
    };
    orig.setCrossingWaypoints(cwRoot, CrossingWaypointData{{Vec2{150.0f, 90.0f}, Vec2{220.0f, 110.0f}}, 1u});
    orig.setCrossingWaypoints(cwOuter, CrossingWaypointData{{Vec2{180.0f, 0.0f}}, 0u});
    orig.setCrossingWaypoints(cwInner, CrossingWaypointData{{Vec2{-80.0f, 5.0f}}, std::nullopt});

    ASSERT_TRUE(orig.setActiveSubgraphId(sgInner));

    FactorySolver origSolver;
    ASSERT_EQ(origSolver.solve(orig).status, FactorySolver::SolverResultStatus::SUCCESS);

    const std::filesystem::path tempPath = std::filesystem::temp_directory_path() / "golden_subgraphs_roundtrip.fpp";
    ASSERT_TRUE(ProjectIO::saveProject(tempPath, orig));

    // Verify JSON structure matches §9.1 additive v2 contract
    {
        std::ifstream ifs(tempPath);
        ASSERT_TRUE(ifs.is_open());
        nlohmann::json savedJson;
        ifs >> savedJson;
        EXPECT_EQ(savedJson.at("format_version").get<int>(), 2);
        const auto& gd = savedJson.at("graph_data");
        EXPECT_EQ(gd.at("active_subgraph_id").get<uint64_t>(), sgInner);
        EXPECT_TRUE(gd.contains("subgraphs"));
        EXPECT_TRUE(gd.contains("crossing_waypoints"));
        EXPECT_TRUE(gd.contains("next_subgraph_id"));
        // Root node must omit subgraph_id; subgraph nodes must include it
        for (const auto& nj : gd.at("nodes")) {
            const uint64_t nid = nj.at("id").get<uint64_t>();
            if (nid == nMiner) {
                EXPECT_FALSE(nj.contains("subgraph_id"));
            } else {
                EXPECT_TRUE(nj.contains("subgraph_id"));
            }
        }
    }

    FactoryGraph loaded(satisfactoryGameData);
    ASSERT_TRUE(ProjectIO::loadProject(tempPath, loaded));
    std::error_code ec;
    std::filesystem::remove(tempPath, ec);

    EXPECT_TRUE(loaded.getLoadWarnings().empty());
    EXPECT_EQ(loaded.getActiveSubgraphId(), sgInner);
    EXPECT_EQ(loaded.getSubgraphs().size(), 3u);

    const Subgraph* lOuter = loaded.getSubgraph(sgOuter);
    ASSERT_NE(lOuter, nullptr);
    EXPECT_EQ(lOuter->name, "Iron Works");
    EXPECT_EQ(lOuter->parent_id, kRootSubgraphId);
    EXPECT_EQ(lOuter->position, (Vec2{320.0f, 140.0f}));
    EXPECT_FALSE(lOuter->muted);
    EXPECT_TRUE(lOuter->hide_unwired_pins);
    EXPECT_EQ(lOuter->accent_color, "teal");
    EXPECT_EQ(lOuter->icon, (SubgraphIconSpec{SubgraphIconKind::Resource, "iron-plate"}));
    EXPECT_TRUE(lOuter->camera.initialized);
    EXPECT_EQ(lOuter->camera.scroll, (Vec2{-120.0f, -40.0f}));
    EXPECT_FLOAT_EQ(lOuter->camera.zoom, 0.85f);
    ASSERT_TRUE(lOuter->portal_positions.contains(pMinerOut));
    EXPECT_EQ(lOuter->portal_positions.at(pMinerOut), (Vec2{-260.0f, 12.0f}));

    const Subgraph* lInner = loaded.getSubgraph(sgInner);
    ASSERT_NE(lInner, nullptr);
    EXPECT_EQ(lInner->parent_id, sgOuter);
    EXPECT_EQ(lInner->accent_color, "#AA44CC");
    EXPECT_EQ(lInner->icon, (SubgraphIconSpec{SubgraphIconKind::Machine, "constructor"}));
    EXPECT_TRUE(lInner->camera.initialized);
    ASSERT_TRUE(lInner->portal_positions.contains(pSmelterOut));
    ASSERT_TRUE(lInner->portal_positions.contains(pSinkIn));
    EXPECT_EQ(lInner->portal_positions.at(pSmelterOut), (Vec2{-210.0f, -15.0f}));
    EXPECT_EQ(lInner->portal_positions.at(pSinkIn), (Vec2{240.0f, 30.0f}));

    const Subgraph* lEmpty = loaded.getSubgraph(sgEmpty);
    ASSERT_NE(lEmpty, nullptr);
    EXPECT_TRUE(lEmpty->muted);
    EXPECT_FALSE(lEmpty->camera.initialized);
    EXPECT_EQ(lEmpty->icon.kind, SubgraphIconKind::Auto);
    EXPECT_TRUE(lEmpty->portal_positions.empty());

    // Node subgraph memberships preserved (including virtual terminal)
    EXPECT_EQ(loaded.getNode(nMiner)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(loaded.getNode(nSmelter)->subgraph_id, sgOuter);
    EXPECT_EQ(loaded.getNode(nPlate)->subgraph_id, sgInner);
    EXPECT_EQ(loaded.getNode(nSink)->subgraph_id, sgOuter);

    // Crossing waypoints round-tripped identically
    ASSERT_NE(loaded.getCrossingWaypoints(cwRoot), nullptr);
    EXPECT_EQ(loaded.getCrossingWaypoints(cwRoot)->waypoints, (std::vector<Vec2>{Vec2{150.0f, 90.0f}, Vec2{220.0f, 110.0f}}));
    EXPECT_EQ(loaded.getCrossingWaypoints(cwRoot)->label_waypoint_index, std::optional<size_t>(1u));
    ASSERT_NE(loaded.getCrossingWaypoints(cwOuter), nullptr);
    EXPECT_EQ(loaded.getCrossingWaypoints(cwOuter)->waypoints, (std::vector<Vec2>{Vec2{180.0f, 0.0f}}));
    EXPECT_EQ(loaded.getCrossingWaypoints(cwOuter)->label_waypoint_index, std::optional<size_t>(0u));
    ASSERT_NE(loaded.getCrossingWaypoints(cwInner), nullptr);
    EXPECT_EQ(loaded.getCrossingWaypoints(cwInner)->waypoints, (std::vector<Vec2>{Vec2{-80.0f, 5.0f}}));
    EXPECT_FALSE(loaded.getCrossingWaypoints(cwInner)->label_waypoint_index.has_value());

    // Solved flow rates match identically after reload
    FactorySolver loadedSolver;
    ASSERT_EQ(loadedSolver.solve(loaded).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(portRatePerMin(loaded, pSinkIn), portRatePerMin(orig, pSinkIn), 1e-6);
    EXPECT_NEAR(loaded.getNode(nPlate)->machine_count, orig.getNode(nPlate)->machine_count, 1e-6);
    EXPECT_NEAR(loaded.getNode(nSmelter)->machine_count, orig.getNode(nSmelter)->machine_count, 1e-6);
}

TEST_F(GoldenTest, ProjectRoundTrip_RootOnlyOmitsSubgraphFieldsAndLoadsV2LegacyCleanly) {
    FactoryGraph g(satisfactoryGameData);
    const uint64_t n1 = g.addNode("Miner", "iron-ore");
    const uint64_t n2 = g.addNode("Smelter", "iron-ingot");
    ASSERT_NE(g.addConnection(g.getNode(n1)->output_ports[0], g.getNode(n2)->input_ports[0]), static_cast<uint64_t>(-1));

    const nlohmann::json serialized = g.serialize();
    // Cleanliness rule (§9.1): omit all subgraph fields when no subgraphs exist
    EXPECT_FALSE(serialized.contains("subgraphs"));
    EXPECT_FALSE(serialized.contains("crossing_waypoints"));
    EXPECT_FALSE(serialized.contains("next_subgraph_id"));
    EXPECT_FALSE(serialized.contains("active_subgraph_id"));
    for (const auto& nj : serialized.at("nodes")) {
        EXPECT_FALSE(nj.contains("subgraph_id"));
    }

    // Reloading a v2 JSON without subgraph keys produces zero warnings and defaults cleanly
    FactoryGraph loaded(satisfactoryGameData);
    ASSERT_TRUE(loaded.deserialize(serialized, satisfactoryGameData));
    EXPECT_TRUE(loaded.getLoadWarnings().empty());
    EXPECT_TRUE(loaded.getSubgraphs().empty());
    EXPECT_EQ(loaded.getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_EQ(loaded.getNode(n1)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(loaded.getNode(n2)->subgraph_id, kRootSubgraphId);
}

TEST_F(GoldenTest, SubgraphLoadRecovery_CyclesOrphansDuplicatesAndNonFinite) {
    FactoryGraph base(satisfactoryGameData);
    const uint64_t nMiner = base.addNode("Miner", "iron-ore");
    const uint64_t nSmelter = base.addNode("Smelter", "iron-ingot");
    const uint64_t pOut = base.getNode(nMiner)->output_ports[0];
    const uint64_t pIn = base.getNode(nSmelter)->input_ports[0];
    ASSERT_NE(base.addConnection(pOut, pIn), static_cast<uint64_t>(-1));

    nlohmann::json corrupted = base.serialize();
    const double nanVal = std::numeric_limits<double>::quiet_NaN();
    corrupted["active_subgraph_id"] = 777; // Dangling active subgraph
    corrupted["subgraphs"] = nlohmann::json::array({
        { {"id", 0}, {"name", "ReservedZero"} },                                       // Invalid ID 0 -> skipped
        { {"name", "MissingId"} },                                                     // Missing ID -> skipped
        { {"id", 1}, {"name", "SelfCycle"}, {"parent_id", 1}, {"pos", {nanVal, 5.0}},  // Self-cycle + NaN pos
          {"camera", {{"scroll", {nanVal, 10.0}}, {"zoom", -3.0}}},                    // Invalid camera values
          {"portal_positions", {{"999999", {10.0, 20.0}}, {"badkey", {1.0, 2.0}},      // Stale + malformed portal
                                {std::to_string(pOut), {nanVal, 0.0}}}} },             // Non-finite portal
        { {"id", 1}, {"name", "DuplicateOne"}, {"parent_id", 0} },                     // Duplicate ID -> skipped
        { {"id", 2}, {"name", "CycleA"}, {"parent_id", 3} },                           // 2-node cycle 2 <-> 3
        { {"id", 3}, {"name", "CycleB"}, {"parent_id", 2} },
        { {"id", 4}, {"name", "OrphanParent"}, {"parent_id", 888} }                    // Missing parent -> Root
    });
    // Point nMiner to missing subgraph 555 (orphan node), nSmelter to valid subgraph 4
    for (auto& nj : corrupted["nodes"]) {
        if (nj["id"].get<uint64_t>() == nMiner) {
            nj["subgraph_id"] = 555;
        } else if (nj["id"].get<uint64_t>() == nSmelter) {
            nj["subgraph_id"] = 4;
        }
    }
    // Add one valid crossing waypoint (Root: pOut -> proxy(4, iron-ore, in)) and one orphaned crossing waypoint
    corrupted["crossing_waypoints"] = nlohmann::json::array({
        {
            {"canvas", 0},
            {"from", {{"kind", "port"}, {"id", pOut}}},
            {"to", {{"kind", "proxy"}, {"id", 4}, {"resource", "iron-ore"}, {"output", false}}},
            {"waypoints", {{100.0, 200.0}, {nanVal, 0.0}}},
            {"label_waypoint", 0}
        },
        {
            {"canvas", 0},
            {"from", {{"kind", "port"}, {"id", 999999}}},
            {"to", {{"kind", "proxy"}, {"id", 4}, {"resource", "iron-ore"}, {"output", false}}},
            {"waypoints", {{10.0, 20.0}}}
        }
    });

    FactoryGraph recovered(satisfactoryGameData);
    ASSERT_TRUE(recovered.deserialize(corrupted, satisfactoryGameData));

    // Must emit load warnings for corrupted entries
    EXPECT_FALSE(recovered.getLoadWarnings().empty());

    // Dangling active_subgraph_id reset to Root
    EXPECT_EQ(recovered.getActiveSubgraphId(), kRootSubgraphId);

    // Valid unique subgraphs 1, 2, 3, 4 survived; ID 0, missing ID, and duplicate ID 1 skipped
    EXPECT_EQ(recovered.getSubgraphs().size(), 4u);
    ASSERT_NE(recovered.getSubgraph(1), nullptr);
    EXPECT_EQ(recovered.getSubgraph(1)->name, "SelfCycle");
    EXPECT_EQ(recovered.getSubgraph(1)->parent_id, kRootSubgraphId);
    EXPECT_EQ(recovered.getSubgraph(1)->position, (Vec2{0.0f, 0.0f}));
    EXPECT_EQ(recovered.getSubgraph(1)->camera.scroll, (Vec2{0.0f, 0.0f}));
    EXPECT_FLOAT_EQ(recovered.getSubgraph(1)->camera.zoom, 1.0f);
    EXPECT_TRUE(recovered.getSubgraph(1)->portal_positions.empty()); // Stale + NaN + malformed all pruned

    // Cycle 2 <-> 3 broken deterministically into an acyclic forest terminating at Root
    ASSERT_NE(recovered.getSubgraph(2), nullptr);
    ASSERT_NE(recovered.getSubgraph(3), nullptr);
    EXPECT_TRUE(recovered.isSubgraphDescendantOf(2, kRootSubgraphId));
    EXPECT_TRUE(recovered.isSubgraphDescendantOf(3, kRootSubgraphId));

    // Orphan parent re-parented to Root
    ASSERT_NE(recovered.getSubgraph(4), nullptr);
    EXPECT_EQ(recovered.getSubgraph(4)->parent_id, kRootSubgraphId);

    // Orphan node moved to Root; valid node kept in subgraph 4
    EXPECT_EQ(recovered.getNode(nMiner)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(recovered.getNode(nSmelter)->subgraph_id, 4u);

    // Valid crossing waypoint preserved (with NaN stripped); orphaned crossing waypoint pruned
    const CrossingWaypointKey validKey{
        kRootSubgraphId,
        VisualEndpointKey{VisualEndpointKind::RealPort, pOut, "", true},
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, 4u, "iron-ore", false}
    };
    EXPECT_EQ(recovered.getAllCrossingWaypoints().size(), 1u);
    ASSERT_NE(recovered.getCrossingWaypoints(validKey), nullptr);
    EXPECT_EQ(recovered.getCrossingWaypoints(validKey)->waypoints, (std::vector<Vec2>{Vec2{100.0f, 200.0f}}));
    EXPECT_EQ(recovered.getCrossingWaypoints(validKey)->label_waypoint_index, std::optional<size_t>(0u));
}
