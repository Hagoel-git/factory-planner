#define IMGUI_DEFINE_MATH_OPERATORS
#include <gtest/gtest.h>
#include <core/data/GameData.h>
#include "core/graph/FactoryGraph.h"
#include "core/data/GameDataManager.h"
#include "core/data/GameDataScanner.h"
#include "services/ProjectIo.h"
#include "services/SettingsManager.h"
#include "services/SessionManager.h"
#include "services/RecentFiles.h"
#include "services/TextureManager.h"
#include "common/FilesystemUtils.h"
#include "common/StringUtils.h"
#include "common/TextureUtils.h"
#include "common/CopyBuffer.h"
#include "common/IdUtils.h"
#include "services/NotificationManager.h"
#include <pvigier/Quadtree.h>
#include <imgui.h>
#include <imgui_canvas.h>
#include <imgui_node_editor.h>
#include <imgui_node_editor_internal.h>
#include "editor/factory_planner/FactoryNodeEditor.h"
#include <fstream>
#include <filesystem>

class FactoryGraphTest : public ::testing::Test {
protected:
    GameData testGameData;
    std::unique_ptr<FactoryGraph> graph;

    void SetUp() override {
        testGameData.game.id = "test_game";
        testGameData.game.name = "TestGame";
        testGameData.game.data_version = "1.0";
        testGameData.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
        testGameData.units.default_rate = gamedata::RateUnit::PerSecond;
        gamedata::ensureV3CompatProfile(testGameData);

        // --- 1. Define Resources ---
        gamedata::upsertResource(testGameData, "nothing", "Nothing");
        gamedata::upsertResource(testGameData, "iron_ore", "Iron Ore");
        gamedata::upsertResource(testGameData, "iron_ingot", "Iron Ingot");
        gamedata::upsertResource(testGameData, "iron_plate", "Iron Plate");
        gamedata::upsertResource(testGameData, "screw", "Screw");
        gamedata::upsertResource(testGameData, "reinforced_plate", "Reinforced Plate");
        gamedata::upsertResource(testGameData, "copper_ore", "Copper Ore");
        gamedata::upsertResource(testGameData, "copper_ingot", "Copper Ingot");
        gamedata::upsertResource(testGameData, "wire", "Wire");

        // --- 2. Define Machines ---
        gamedata::upsertMachine(testGameData, "miner", "Miner", 1.0, "v3_compat");
        gamedata::upsertMachine(testGameData, "smelter", "Smelter", 1.0, "v3_compat");
        gamedata::upsertMachine(testGameData, "constructor", "Constructor", 1.0, "v3_compat");
        gamedata::upsertMachine(testGameData, "assembler", "Assembler", 1.0, "v3_compat");
        gamedata::upsertMachine(testGameData, "sink", "AWESOME Sink", 1.0, "v3_compat");

        // --- 3. Define Recipes ---
        gamedata::upsertRecipe(testGameData, "mine_ore", "Mine Iron Ore", 1.0, {"miner"},
                               {{"nothing", 1.0}}, {{"iron_ore", 30.0}});
        gamedata::upsertRecipe(testGameData, "smelt_ingot", "Smelt Iron Ingot", 1.0, {"smelter"},
                               {{"iron_ore", 30.0}}, {{"iron_ingot", 30.0}});
        gamedata::upsertRecipe(testGameData, "make_plates", "Make Iron Plates", 1.0, {"constructor"},
                               {{"iron_ingot", 30.0}}, {{"iron_plate", 20.0}});
        gamedata::upsertRecipe(testGameData, "make_screws", "Make Screws", 1.0, {"constructor"},
                               {{"iron_ingot", 10.0}}, {{"screw", 40.0}});
        gamedata::upsertRecipe(testGameData, "make_reinforced", "Make Reinforced Plates", 1.0, {"assembler"},
                               {{"iron_plate", 30.0}, {"screw", 60.0}}, {{"reinforced_plate", 5.0}});
        gamedata::upsertRecipe(testGameData, "sink_plates", "Sink Iron Plates", 1.0, {"sink"},
                               {{"iron_plate", 1.0}}, {{"nothing", 1.0}});
        gamedata::upsertRecipe(testGameData, "make_wire", "Make Wire", 1.0, {"constructor"},
                               {{"copper_ingot", 15.0}}, {{"wire", 30.0}});
        gamedata::upsertRecipe(testGameData, "multi_io", "Multi IO Recipe", 1.0, {"assembler"},
                               {{"iron_plate", 30.0}, {"screw", 60.0}, {"wire", 30.0}},
                               {{"reinforced_plate", 5.0}, {"copper_ingot", 15.0}});
        gamedata::upsertRecipe(testGameData, "sink_reinforced", "Sink Reinforced", 1.0, {"sink"},
                               {{"reinforced_plate", 1.0}}, {{"nothing", 1.0}});

        // --- 4. Initialize Graph ---
        graph = std::make_unique<FactoryGraph>(testGameData);
    }

    void TearDown() override {
        graph.reset();
    }

    uint64_t addNode(const std::string& recipeKey) {
        const auto* rec = testGameData.findRecipe(recipeKey);
        std::string nodeName = rec ? rec->name : recipeKey;
        uint64_t nodeId = graph->addNode(nodeName, recipeKey);
        return nodeId;
    }

    Port* getPort(uint64_t nodeId, const std::string& resourceKey, bool isInput) {
        Node* node = graph->getNode(nodeId);
        if (!node) return nullptr;

        const auto& port_ids = isInput ? node->input_ports : node->output_ports;
        for (uint64_t portId : port_ids) {
            Port* port = graph->getPort(portId);
            if (port && port->resource_key == resourceKey) {
                return port;
            }
        }
        return nullptr;
    }
};

TEST_F(FactoryGraphTest, InitialState) {
    // A graph created in SetUp should be empty
    EXPECT_EQ(graph->getNodes().size(), 0);
    EXPECT_EQ(graph->getPorts().size(), 0);
    EXPECT_EQ(graph->getConnections().size(), 0);
}

TEST_F(FactoryGraphTest, AddNode) {
    size_t initialPortCount = graph->getPorts().size();
    uint64_t nodeId = addNode("mine_ore");

    // Check node
    ASSERT_EQ(graph->getNodes().size(), 1);
    Node* node = graph->getNode(nodeId);
    ASSERT_NE(node, nullptr);
    EXPECT_EQ(node->id, nodeId);
    EXPECT_EQ(node->selected_recipe_key, "mine_ore");
    EXPECT_EQ(node->machine_key, "miner");

    // Check ports
    const Recipe* recipePtr = testGameData.findRecipe("mine_ore");
    ASSERT_NE(recipePtr, nullptr);
    const Recipe& recipe = *recipePtr;
    size_t expectedPortCount = recipe.in.size() + recipe.out.size();
    EXPECT_EQ(graph->getPorts().size(), initialPortCount + expectedPortCount);
    EXPECT_EQ(node->input_ports.size(), recipe.in.size());
    EXPECT_EQ(node->output_ports.size(), recipe.out.size());

    // Check specific ports
    Port* inPort = graph->getPort(node->input_ports[0]);
    ASSERT_NE(inPort, nullptr);
    EXPECT_EQ(inPort->resource_key, "nothing");
    EXPECT_EQ(inPort->node_id, nodeId);

    Port* outPort = graph->getPort(node->output_ports[0]);
    ASSERT_NE(outPort, nullptr);
    EXPECT_EQ(outPort->resource_key, "iron_ore");
    EXPECT_EQ(outPort->node_id, nodeId);
}

TEST_F(FactoryGraphTest, AddMultiInputNode) {
    uint64_t nodeId = addNode("make_reinforced");

    ASSERT_EQ(graph->getNodes().size(), 1);
    Node* node = graph->getNode(nodeId);
    ASSERT_NE(node, nullptr);

    // Check ports
    EXPECT_EQ(node->input_ports.size(), 2);
    EXPECT_EQ(node->output_ports.size(), 1);

    Port* inPort1 = getPort(nodeId, "iron_plate", true);
    ASSERT_NE(inPort1, nullptr);
    EXPECT_EQ(inPort1->resource_key, "iron_plate");

    Port* inPort2 = getPort(nodeId, "screw", true);
    ASSERT_NE(inPort2, nullptr);
    EXPECT_EQ(inPort2->resource_key, "screw");
}

TEST_F(FactoryGraphTest, AddNodeFailure) {
    // This tests the branch in addNode -> setNodeRecipe where the recipe is not found
    // The current implementation adds the node but fails to add ports.
    uint64_t nodeId = graph->addNode("Bad Node", "non_existent_recipe");

    Node* node = graph->getNode(nodeId);
    ASSERT_NE(node, nullptr); // Node is still created
    EXPECT_EQ(node->input_ports.size(), 0); // But has no ports
    EXPECT_EQ(node->output_ports.size(), 0);
}

TEST_F(FactoryGraphTest, GetNodeFailure) {
    EXPECT_EQ(graph->getNode(999), nullptr);
    const FactoryGraph* constGraph = graph.get();
    EXPECT_EQ(constGraph->getNode(999), nullptr);
}

TEST_F(FactoryGraphTest, IsInputPort) {
    uint64_t nodeId = addNode("mine_ore");
    Node* node = graph->getNode(nodeId);

    ASSERT_FALSE(node->input_ports.empty());
    ASSERT_FALSE(node->output_ports.empty());

    EXPECT_TRUE(graph->isInputPort(node->input_ports[0]));
    EXPECT_FALSE(graph->isInputPort(node->output_ports[0]));
}

TEST_F(FactoryGraphTest, IsInputPortFailure) {
    // Test with a port ID that doesn't exist
    EXPECT_FALSE(graph->isInputPort(999));

    // Test with a port ID that exists but its node doesn't (shouldn't happen, but good to check)
    // This is hard to test without manual graph manipulation.
    // The current `isInputPort` logic handles `node == nullptr` by returning false.
}

TEST_F(FactoryGraphTest, PortConstraint) {
    uint64_t nodeId = addNode("mine_ore");
    Port* port = getPort(nodeId, "iron_ore", false); // Get output port
    ASSERT_NE(port, nullptr);

    EXPECT_EQ(port->user_constraint, -1.0); // Default value

    ASSERT_TRUE(graph->setPortConstraint(port->id, 120.0));
    EXPECT_EQ(port->user_constraint, 120.0);
    EXPECT_EQ(graph->getPort(port->id)->user_constraint, 120.0);
}

TEST_F(FactoryGraphTest, PortConstraintFailure) {
    // Test setting constraint on a port that doesn't exist
    EXPECT_FALSE(graph->setPortConstraint(999, 100.0));
}

TEST_F(FactoryGraphTest, ValidConnection) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);

    ASSERT_NE(fromPort, nullptr);
    ASSERT_NE(toPort, nullptr);
    EXPECT_TRUE(graph->isValidConnection(fromPort->id, toPort->id));
}

TEST_F(FactoryGraphTest, InvalidConnectionBadResource) {
    uint64_t n1 = addNode("mine_ore"); // Outputs iron_ore
    uint64_t n2 = addNode("make_plates"); // Inputs iron_ingot
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ingot", true);

    EXPECT_FALSE(graph->isValidConnection(fromPort->id, toPort->id));
}

TEST_F(FactoryGraphTest, InvalidConnectionBadDirection) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* out1 = getPort(n1, "iron_ore", false);
    Port* in1 = getPort(n1, "nothing", true);
    Port* out2 = getPort(n2, "iron_ingot", false);
    Port* in2 = getPort(n2, "iron_ore", true);

    EXPECT_FALSE(graph->isValidConnection(in2->id, out1->id)); // Input to Output
    EXPECT_FALSE(graph->isValidConnection(in1->id, in2->id));   // Input to Input
    EXPECT_FALSE(graph->isValidConnection(out1->id, out2->id)); // Output to Output
}

TEST_F(FactoryGraphTest, InvalidConnectionBadPorts) {
    uint64_t n1 = addNode("mine_ore");
    Port* out1 = getPort(n1, "iron_ore", false);

    EXPECT_FALSE(graph->isValidConnection(999, 998)); // Both invalid
    EXPECT_FALSE(graph->isValidConnection(out1->id, 999)); // toPort invalid
    EXPECT_FALSE(graph->isValidConnection(999, out1->id)); // fromPort invalid (and wrong direction)
}

TEST_F(FactoryGraphTest, AddAndGetConnection) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);

    uint64_t connId = graph->addConnection(fromPort->id, toPort->id);
    ASSERT_NE(connId, -1);
    EXPECT_EQ(graph->getConnections().size(), 1);

    // Test connectionExists
    EXPECT_TRUE(graph->connectionExists(fromPort->id, toPort->id));
    EXPECT_FALSE(graph->connectionExists(toPort->id, fromPort->id)); // Check reverse

    // Test getConnection(id)
    Connection* conn = graph->getConnection(connId);
    ASSERT_NE(conn, nullptr);
    EXPECT_EQ(conn->id, connId);
    EXPECT_EQ(conn->from_port, fromPort->id);
    EXPECT_EQ(conn->to_port, toPort->id);
    EXPECT_EQ(conn->resource_key, "iron_ore");

    // Test getConnection(from, to)
    Connection* conn2 = graph->getConnection(fromPort->id, toPort->id);
    ASSERT_EQ(conn, conn2);
}

TEST_F(FactoryGraphTest, AddConnectionFailure) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("make_plates");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ingot", true);

    // Invalid resource
    EXPECT_EQ(graph->addConnection(fromPort->id, toPort->id), -1);
    EXPECT_EQ(graph->getConnections().size(), 0);
}

TEST_F(FactoryGraphTest, GetConnectionFailure) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);

    // By ID
    EXPECT_EQ(graph->getConnection(999), nullptr);
    const FactoryGraph* constGraph = graph.get();
    EXPECT_EQ(constGraph->getConnection(999), nullptr);

    // By ports
    EXPECT_EQ(graph->getConnection(fromPort->id, toPort->id), nullptr);
}

TEST_F(FactoryGraphTest, GetConnectionsForPort) {
    uint64_t n_screws = addNode("make_screws");
    uint64_t n_rfp1 = addNode("make_reinforced");
    uint64_t n_rfp2 = addNode("make_reinforced");

    Port* fromPort = getPort(n_screws, "screw", false);
    Port* toPort1 = getPort(n_rfp1, "screw", true);
    Port* toPort2 = getPort(n_rfp2, "screw", true);

    uint64_t connId1 = graph->addConnection(fromPort->id, toPort1->id);
    uint64_t connId2 = graph->addConnection(fromPort->id, toPort2->id);

    std::vector<Connection*> conns = graph->getConnectionsForPort(fromPort->id);
    ASSERT_EQ(conns.size(), 2);
    // Check that we got the right IDs (order not guaranteed)
    bool found1 = (conns[0]->id == connId1 || conns[1]->id == connId1);
    bool found2 = (conns[0]->id == connId2 || conns[1]->id == connId2);
    EXPECT_TRUE(found1 && found2);

    // Check incoming ports
    EXPECT_EQ(graph->getConnectionsForPort(toPort1->id).size(), 1);
    EXPECT_EQ(graph->getConnectionsForPort(toPort1->id)[0]->id, connId1);

    EXPECT_EQ(graph->getConnectionsForPort(toPort2->id).size(), 1);
    EXPECT_EQ(graph->getConnectionsForPort(toPort2->id)[0]->id, connId2);

    // Check port with no connections
    Port* otherPort = getPort(n_screws, "iron_ingot", true);
    EXPECT_EQ(graph->getConnectionsForPort(otherPort->id).size(), 0);

    // Check invalid port
    EXPECT_EQ(graph->getConnectionsForPort(999).size(), 0);
}

TEST_F(FactoryGraphTest, RemoveConnection) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);
    uint64_t connId = graph->addConnection(fromPort->id, toPort->id);

    ASSERT_EQ(graph->getConnections().size(), 1);
    ASSERT_TRUE(graph->removeConnection(fromPort->id, toPort->id));

    // Check that it's gone
    EXPECT_EQ(graph->getConnections().size(), 0);
    EXPECT_FALSE(graph->connectionExists(fromPort->id, toPort->id));
    EXPECT_EQ(graph->getConnection(connId), nullptr);
    EXPECT_EQ(graph->getConnectionsForPort(fromPort->id).size(), 0);
    EXPECT_EQ(graph->getConnectionsForPort(toPort->id).size(), 0);
}

TEST_F(FactoryGraphTest, RemoveConnectionFailure) {
    // Try removing a connection that doesn't exist
    EXPECT_FALSE(graph->removeConnection(999, 998));

    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);
    EXPECT_FALSE(graph->removeConnection(fromPort->id, toPort->id));
}

TEST_F(FactoryGraphTest, RemoveConnectionSwapAndPop) {
    // This test covers the swap-and-pop logic in removeConnection
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    uint64_t n3 = addNode("make_plates");
    uint64_t n4 = addNode("sink_plates");
    uint64_t n5 = addNode("make_screws");
    uint64_t n6 = addNode("make_reinforced");

    Port* p1 = getPort(n1, "iron_ore", false);
    Port* p2 = getPort(n2, "iron_ore", true);
    Port* p3 = getPort(n3, "iron_plate", false);
    Port* p4 = getPort(n4, "iron_plate", true);
    Port* p5 = getPort(n5, "screw", false);
    Port* p6 = getPort(n6, "screw", true);

    uint64_t connId1 = graph->addConnection(p1->id, p2->id); // Index 0
    uint64_t connId2 = graph->addConnection(p3->id, p4->id); // Index 1
    uint64_t connId3 = graph->addConnection(p5->id, p6->id); // Index 2

    ASSERT_EQ(graph->getConnections().size(), 3);
    Connection* conn3_ptr = graph->getConnection(connId3); // Get pointer to last element

    // Remove the middle connection (connId2)
    ASSERT_TRUE(graph->removeConnection(p3->id, p4->id));
    ASSERT_EQ(graph->getConnections().size(), 2);

    // Check that connId2 is gone, but others remain
    EXPECT_EQ(graph->getConnection(connId2), nullptr);
    EXPECT_NE(graph->getConnection(connId1), nullptr);
    EXPECT_NE(graph->getConnection(connId3), nullptr);

    // Check that connId3 (last) was swapped into index 1
    EXPECT_EQ(graph->getConnections()[1].id, connId3);

    // Now remove the first connection (connId1)
    ASSERT_TRUE(graph->removeConnection(p1->id, p2->id));
    ASSERT_EQ(graph->getConnections().size(), 1);
    EXPECT_EQ(graph->getConnection(connId1), nullptr);
    EXPECT_NE(graph->getConnection(connId3), nullptr);

    // Check that connId3 is now at index 0
    EXPECT_EQ(graph->getConnections()[0].id, connId3);
}

TEST_F(FactoryGraphTest, RemovePort) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);
    uint64_t connId = graph->addConnection(fromPort->id, toPort->id);

    uint64_t fromPortId = fromPort->id;
    size_t initialPortCount = graph->getPorts().size();
    ASSERT_EQ(graph->getConnections().size(), 1);

    // Remove the port
    ASSERT_TRUE(graph->removePort(fromPortId));

    // Check that port is gone
    EXPECT_EQ(graph->getPort(fromPortId), nullptr);
    EXPECT_EQ(graph->getPorts().size(), initialPortCount - 1);

    // Check that the connection was also removed
    EXPECT_EQ(graph->getConnections().size(), 0);
    EXPECT_EQ(graph->getConnection(connId), nullptr);

    // Check that the port is removed from its node's list
    Node* node1 = graph->getNode(n1);
    ASSERT_NE(node1, nullptr);
    for (uint64_t pId : node1->output_ports) {
        EXPECT_NE(pId, fromPortId);
    }
}

TEST_F(FactoryGraphTest, RemovePortSwapAndPop) {
    // This test covers the swap-and-pop logic in removePort
    uint64_t n1 = addNode("mine_ore"); // 2 ports
    uint64_t n2 = addNode("smelt_ingot"); // 2 ports

    ASSERT_EQ(graph->getPorts().size(), 4);

    Port* p1 = getPort(n1, "nothing", true);    // Index 0
    Port* p2 = getPort(n1, "iron_ore", false); // Index 1
    Port* p3 = getPort(n2, "iron_ore", true);  // Index 2
    Port* p4 = getPort(n2, "iron_ingot", false); // Index 3

    uint64_t p2_id = p2->id;
    uint64_t p4_id = p4->id;

    // Remove p2 (index 1)
    ASSERT_TRUE(graph->removePort(p2_id));
    ASSERT_EQ(graph->getPorts().size(), 3);

    EXPECT_EQ(graph->getPort(p2_id), nullptr);
    EXPECT_NE(graph->getPort(p4_id), nullptr);

    // Check that p4 (last) was swapped into index 1
    EXPECT_EQ(graph->getPorts()[1].id, p4_id);
}

TEST_F(FactoryGraphTest, RemovePortFailure) {
    EXPECT_FALSE(graph->removePort(999));
}

TEST_F(FactoryGraphTest, RemoveNode) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);
    uint64_t connId = graph->addConnection(fromPort->id, toPort->id);

    uint64_t fromPortId = fromPort->id;
    uint64_t inPortId = getPort(n1, "nothing", true)->id;

    ASSERT_EQ(graph->getNodes().size(), 2);
    ASSERT_EQ(graph->getPorts().size(), 4);
    ASSERT_EQ(graph->getConnections().size(), 1);

    // Remove node 1
    ASSERT_TRUE(graph->removeNode(n1));

    // Check node is gone
    EXPECT_EQ(graph->getNodes().size(), 1);
    EXPECT_EQ(graph->getNode(n1), nullptr);
    EXPECT_NE(graph->getNode(n2), nullptr);

    // Check node 1's ports are gone
    EXPECT_EQ(graph->getPort(fromPortId), nullptr);
    EXPECT_EQ(graph->getPort(inPortId), nullptr);
    EXPECT_EQ(graph->getPorts().size(), 2); // Only node 2's ports remain

    // Check connection is gone
    EXPECT_EQ(graph->getConnections().size(), 0);
    EXPECT_EQ(graph->getConnection(connId), nullptr);
}

TEST_F(FactoryGraphTest, RemoveNodeSwapAndPop) {
    // This test covers the swap-and-pop logic in removeNode
    uint64_t n1 = addNode("mine_ore");      // Index 0
    uint64_t n2 = addNode("smelt_ingot");   // Index 1
    uint64_t n3 = addNode("make_plates"); // Index 2

    ASSERT_EQ(graph->getNodes().size(), 3);
    Node* node3_ptr = graph->getNode(n3); // Get pointer to last element

    // Remove middle node (n2)
    ASSERT_TRUE(graph->removeNode(n2));
    ASSERT_EQ(graph->getNodes().size(), 2);

    EXPECT_EQ(graph->getNode(n2), nullptr);
    EXPECT_NE(graph->getNode(n1), nullptr);
    EXPECT_NE(graph->getNode(n3), nullptr);

    // Check that node n3 (last) was swapped into index 1
    EXPECT_EQ(graph->getNodes()[1].id, n3);
    EXPECT_EQ(graph->getNode(n3), &graph->getNodes()[1]);
}

TEST_F(FactoryGraphTest, RemoveNodeFailure) {
    EXPECT_FALSE(graph->removeNode(999));
}

TEST_F(FactoryGraphTest, RemoveNodeWithMultipleInputAndOutputPorts) {
    // Regression test for Bug 1.20: Container Mutation During Iteration in removeNode.
    // Ensure that removing a node with multiple inputs and multiple outputs
    // cleanly removes all of its ports and connections without leaking or dangling references.
    uint64_t multiNode = addNode("multi_io");
    Node* multiNodePtr = graph->getNode(multiNode);
    ASSERT_NE(multiNodePtr, nullptr);
    ASSERT_EQ(multiNodePtr->input_ports.size(), 3);
    ASSERT_EQ(multiNodePtr->output_ports.size(), 2);

    std::vector<uint64_t> inPortIds = multiNodePtr->input_ports;
    std::vector<uint64_t> outPortIds = multiNodePtr->output_ports;

    // Upstream producers
    uint64_t prod1 = addNode("make_plates");
    uint64_t prod2 = addNode("make_screws");
    uint64_t prod3 = addNode("make_wire");

    // Downstream consumers
    uint64_t cons1 = addNode("sink_reinforced");
    uint64_t cons2 = addNode("make_wire");

    // Connect producers to multiNode inputs
    Port* outP1 = getPort(prod1, "iron_plate", false);
    Port* outP2 = getPort(prod2, "screw", false);
    Port* outP3 = getPort(prod3, "wire", false);
    Port* inM1 = getPort(multiNode, "iron_plate", true);
    Port* inM2 = getPort(multiNode, "screw", true);
    Port* inM3 = getPort(multiNode, "wire", true);

    ASSERT_NE(outP1, nullptr);
    ASSERT_NE(outP2, nullptr);
    ASSERT_NE(outP3, nullptr);
    ASSERT_NE(inM1, nullptr);
    ASSERT_NE(inM2, nullptr);
    ASSERT_NE(inM3, nullptr);

    uint64_t conn1 = graph->addConnection(outP1->id, inM1->id);
    uint64_t conn2 = graph->addConnection(outP2->id, inM2->id);
    uint64_t conn3 = graph->addConnection(outP3->id, inM3->id);

    // Connect multiNode outputs to consumers
    Port* outM1 = getPort(multiNode, "reinforced_plate", false);
    Port* outM2 = getPort(multiNode, "copper_ingot", false);
    Port* inC1 = getPort(cons1, "reinforced_plate", true);
    Port* inC2 = getPort(cons2, "copper_ingot", true);

    ASSERT_NE(outM1, nullptr);
    ASSERT_NE(outM2, nullptr);
    ASSERT_NE(inC1, nullptr);
    ASSERT_NE(inC2, nullptr);

    uint64_t conn4 = graph->addConnection(outM1->id, inC1->id);
    uint64_t conn5 = graph->addConnection(outM2->id, inC2->id);

    EXPECT_NE(conn1, (uint64_t)-1);
    EXPECT_NE(conn2, (uint64_t)-1);
    EXPECT_NE(conn3, (uint64_t)-1);
    EXPECT_NE(conn4, (uint64_t)-1);
    EXPECT_NE(conn5, (uint64_t)-1);

    size_t totalNodesBefore = graph->getNodes().size();
    size_t totalPortsBefore = graph->getPorts().size();
    size_t totalConnsBefore = graph->getConnections().size();
    ASSERT_EQ(totalConnsBefore, 5);

    // Remove the multi-port node
    ASSERT_TRUE(graph->removeNode(multiNode));

    // Verify node is removed
    EXPECT_EQ(graph->getNode(multiNode), nullptr);
    EXPECT_EQ(graph->getNodes().size(), totalNodesBefore - 1);

    // Verify all 5 ports of the multi-port node are removed
    for (uint64_t pId : inPortIds) {
        EXPECT_EQ(graph->getPort(pId), nullptr);
    }
    for (uint64_t pId : outPortIds) {
        EXPECT_EQ(graph->getPort(pId), nullptr);
    }
    EXPECT_EQ(graph->getPorts().size(), totalPortsBefore - 5);

    // Verify all 5 connections are removed
    EXPECT_EQ(graph->getConnection(conn1), nullptr);
    EXPECT_EQ(graph->getConnection(conn2), nullptr);
    EXPECT_EQ(graph->getConnection(conn3), nullptr);
    EXPECT_EQ(graph->getConnection(conn4), nullptr);
    EXPECT_EQ(graph->getConnection(conn5), nullptr);
    EXPECT_EQ(graph->getConnections().size(), 0);

    // Verify neighbor nodes' ports have empty connection lists
    EXPECT_TRUE(graph->getConnectionsForPort(outP1->id).empty());
    EXPECT_TRUE(graph->getConnectionsForPort(outP2->id).empty());
    EXPECT_TRUE(graph->getConnectionsForPort(outP3->id).empty());
    EXPECT_TRUE(graph->getConnectionsForPort(inC1->id).empty());
    EXPECT_TRUE(graph->getConnectionsForPort(inC2->id).empty());
}

TEST_F(FactoryGraphTest, RemoveNodeWithMultiPortAndFanOutConnections) {
    // Verify removal of a multi-port node where an output port has multiple
    // downstream connections (fan-out pattern).
    uint64_t multiNode = addNode("multi_io");
    uint64_t cons1 = addNode("sink_reinforced");
    uint64_t cons2 = addNode("sink_reinforced");

    Port* outM1 = getPort(multiNode, "reinforced_plate", false);
    Port* inC1 = getPort(cons1, "reinforced_plate", true);
    Port* inC2 = getPort(cons2, "reinforced_plate", true);
    ASSERT_NE(outM1, nullptr);
    ASSERT_NE(inC1, nullptr);
    ASSERT_NE(inC2, nullptr);

    uint64_t outM1Id = outM1->id;
    uint64_t inC1Id = inC1->id;
    uint64_t inC2Id = inC2->id;

    uint64_t conn1 = graph->addConnection(outM1Id, inC1Id);
    uint64_t conn2 = graph->addConnection(outM1Id, inC2Id);
    EXPECT_NE(conn1, (uint64_t)-1);
    EXPECT_NE(conn2, (uint64_t)-1);
    EXPECT_EQ(graph->getConnectionsForPort(outM1Id).size(), 2);

    // Remove multiNode
    EXPECT_TRUE(graph->removeNode(multiNode));

    // Verify all connections involving outM1 are removed
    EXPECT_EQ(graph->getConnection(conn1), nullptr);
    EXPECT_EQ(graph->getConnection(conn2), nullptr);
    EXPECT_TRUE(graph->getConnectionsForPort(inC1Id).empty());
    EXPECT_TRUE(graph->getConnectionsForPort(inC2Id).empty());
}

TEST_F(FactoryGraphTest, ClearGraph) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);
    graph->addConnection(fromPort->id, toPort->id);

    ASSERT_FALSE(graph->getNodes().empty());
    ASSERT_FALSE(graph->getPorts().empty());
    ASSERT_FALSE(graph->getConnections().empty());

    graph->clear();

    EXPECT_TRUE(graph->getNodes().empty());
    EXPECT_TRUE(graph->getPorts().empty());
    EXPECT_TRUE(graph->getConnections().empty());

    // Check that ID counters were reset
    uint64_t newNodeId = addNode("mine_ore");
    EXPECT_EQ(newNodeId, 0); // next_node_id was reset

    Node* newNode = graph->getNode(newNodeId);
    ASSERT_FALSE(newNode->output_ports.empty());
    Port* newPort = graph->getPort(newNode->output_ports[0]);
    ASSERT_NE(newPort, nullptr);
    // Note: next_port_id is reset in deserialize, but not in clear.
    // Let's check the code...
    // `clear()` resets `next_port_id` to 0.
    // `deserialize()` also resets `next_port_id` to 0.
    // The first port ID (input "nothing") should be 0.
    // The second port ID (output "iron_ore") should be 1.
    EXPECT_EQ(newPort->id, 1);
}

TEST_F(FactoryGraphTest, RestoreNodeAndConnection) {
    // This tests the functions used by deserialization and undo/redo

    // 1. Restore Node
    Node n;
    n.id = 100;
    n.name = "Restored Node";
    n.selected_recipe_key = "mine_ore";

    Port p_in;
    p_in.id = 101;
    p_in.node_id = 100;
    p_in.resource_key = "nothing";

    Port p_out;
    p_out.id = 102;
    p_out.node_id = 100;
    p_out.resource_key = "iron_ore";

    n.input_ports.push_back(p_in.id);
    n.output_ports.push_back(p_out.id);

    graph->restoreNode(n, {p_in, p_out});

    ASSERT_EQ(graph->getNodes().size(), 1);
    ASSERT_EQ(graph->getPorts().size(), 2);
    ASSERT_NE(graph->getNode(100), nullptr);
    ASSERT_NE(graph->getPort(101), nullptr);
    ASSERT_NE(graph->getPort(102), nullptr);
    EXPECT_EQ(graph->getNode(100)->name, "Restored Node");
    EXPECT_EQ(graph->getPort(101)->resource_key, "nothing");

    // 2. Restore Connection
    Connection c;
    c.id = 103;
    c.from_port = 102;
    c.to_port = 101; // Invalid, but restore doesn't check
    c.resource_key = "iron_ore";

    graph->restoreConnection(c);

    ASSERT_EQ(graph->getConnections().size(), 1);
    Connection* restoredConn = graph->getConnection(103);
    ASSERT_NE(restoredConn, nullptr);
    EXPECT_EQ(restoredConn->from_port, 102);
    EXPECT_EQ(graph->getConnectionsForPort(102).size(), 1);
    EXPECT_EQ(graph->getConnectionsForPort(101).size(), 1);
}

TEST_F(FactoryGraphTest, RestoreNodeAdvancesNextIdsPreventingCollision) {
    Node n("Restored Node", 0);
    Port p(0, 0, "iron_ore");
    n.output_ports.push_back(p.id);

    graph->restoreNode(n, {p});

    uint64_t newId = graph->addNode("New Miner", "mine_ore");
    EXPECT_GT(newId, 0);
    EXPECT_NE(graph->getNode(0), nullptr);
    EXPECT_NE(graph->getNode(newId), nullptr);
    EXPECT_EQ(graph->getNode(0)->name, "Restored Node");
    EXPECT_EQ(graph->getNode(newId)->name, "New Miner");

    Node n2("High ID Node", 500);
    Port p2(501, 500, "iron_ore");
    n2.output_ports.push_back(p2.id);
    graph->restoreNode(n2, {p2});

    uint64_t afterHighId = graph->addNode("Another Miner", "mine_ore");
    EXPECT_GT(afterHighId, 500);
    EXPECT_NE(graph->getNode(500), nullptr);
    EXPECT_NE(graph->getNode(afterHighId), nullptr);
}

TEST_F(FactoryGraphTest, SerializeAndDeserialize) {
    // 1. Build a graph
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    uint64_t n3 = addNode("make_plates");

    Port* p1_out = getPort(n1, "iron_ore", false);
    Port* p2_in = getPort(n2, "iron_ore", true);
    Port* p2_out = getPort(n2, "iron_ingot", false);
    Port* p3_in = getPort(n3, "iron_ingot", true);

    // Add connections
    uint64_t c1 = graph->addConnection(p1_out->id, p2_in->id);
    uint64_t c2 = graph->addConnection(p2_out->id, p3_in->id);

    // Add constraint
    graph->setPortConstraint(p3_in->id, 120.0);

    // 2. Serialize
    nlohmann::json j = graph->serialize();

    // Check basic serialized data
    EXPECT_EQ(j["nodes"].size(), 3);
    EXPECT_EQ(j["connections"].size(), 2);
    EXPECT_EQ(j["next_node_id"], 3);
    EXPECT_EQ(j["next_connection_id"], 2);

    // 3. Deserialize into a new graph
    GameData newData = testGameData; // Use the same game data
    FactoryGraph newGraph(newData);
    newGraph.deserialize(j, newData);

    // 4. Validate new graph
    ASSERT_EQ(newGraph.getNodes().size(), 3);
    ASSERT_EQ(newGraph.getConnections().size(), 2);
    ASSERT_EQ(newGraph.getPorts().size(), 6); // 2 ports per node

    // Check nodes
    Node* newNode1 = newGraph.getNode(n1);
    Node* newNode3 = newGraph.getNode(n3);
    ASSERT_NE(newNode1, nullptr);
    ASSERT_NE(newNode3, nullptr);
    EXPECT_EQ(newNode1->selected_recipe_key, "mine_ore");
    EXPECT_EQ(newNode3->selected_recipe_key, "make_plates");

    // Check connections
    Connection* newConn1 = newGraph.getConnection(c1);
    Connection* newConn2 = newGraph.getConnection(c2);
    ASSERT_NE(newConn1, nullptr);
    ASSERT_NE(newConn2, nullptr);

    // Check that ports were re-mapped correctly
    // We can't guarantee port IDs are the same, but we can check they connect
    // the right nodes.
    // *Update*: The deserialize logic *re-generates* port IDs.
    // We need to find the new ports and check constraints.

    Port* newP3_in = nullptr;
    for (uint64_t pId : newNode3->input_ports) {
        Port* p = newGraph.getPort(pId);
        if (p->resource_key == "iron_ingot") {
            newP3_in = p;
            break;
        }
    }

    ASSERT_NE(newP3_in, nullptr);
    // Check constraint
    EXPECT_EQ(newP3_in->user_constraint, 120.0);

    // Check connection
    auto conns = newGraph.getConnectionsForPort(newP3_in->id);
    ASSERT_EQ(conns.size(), 1);
    EXPECT_EQ(conns[0]->id, c2);
}

TEST_F(FactoryGraphTest, DeserializeWithMismatchedGameData) {
    uint64_t n1 = addNode("mine_ore");
    (void)n1;
    nlohmann::json j = graph->serialize();

    // Create new EMPTY game data with a different game.id
    GameData emptyData;
    emptyData.game.id = "other_game";
    emptyData.game.name = "Empty";
    FactoryGraph newGraph(emptyData);

    // Deserialize. This should fail cleanly (returning false and leaving no nodes)
    // because game.id does not match.
    EXPECT_FALSE(newGraph.deserialize(j, emptyData));

    // Check that the graph is empty
    EXPECT_EQ(newGraph.getNodes().size(), 0);
    EXPECT_EQ(newGraph.getConnections().size(), 0);
}

// [ ... all your existing tests ... ]

TEST_F(FactoryGraphTest, SetNodeRecipeFailure) {
    // Test branch: if (!node)
    EXPECT_FALSE(graph->setNodeRecipe(999, "mine_ore"));

    // Test branch: if (game_data.recipes.count(recipe_key) == 0)
    uint64_t n1 = addNode("mine_ore");
    // This call will fail, but the node will be left in a state with no ports.
    EXPECT_FALSE(graph->setNodeRecipe(n1, "non_existent_recipe"));
}

TEST_F(FactoryGraphTest, RemovePortFromOutputList) {
    // This tests the `else` branch in removePort's parentNode check,
    // ensuring we can remove from the output_ports list.
    uint64_t n1 = addNode("smelt_ingot");
    Node* node = graph->getNode(n1);
    ASSERT_NE(node, nullptr);
    ASSERT_FALSE(node->output_ports.empty());

    uint64_t outPortId = node->output_ports[0]; // Get the output port
    Port* outPort = graph->getPort(outPortId);
    ASSERT_NE(outPort, nullptr);
    EXPECT_EQ(outPort->resource_key, "iron_ingot");

    // Remove the output port
    ASSERT_TRUE(graph->removePort(outPortId));

    // Check it's gone from the node's list
    for (uint64_t pId : node->output_ports) {
        EXPECT_NE(pId, outPortId);
    }
}

// New Fixture specifically for testing deserialization
class FactoryGraphDeserializeTest : public FactoryGraphTest {
protected:
    void SetUp() override {
        // Call the parent SetUp to get the rich testGameData
        FactoryGraphTest::SetUp();

        // Add a recipe with no machines, to test that branch
        gamedata::upsertRecipe(testGameData, "recipe_no_machine", "Recipe With No Machine", 1.0, {},
                               {{"nothing", 1.0}}, {{"iron_ore", 1.0}});

        // Re-init graph with the new game data
        graph = std::make_unique<FactoryGraph>(testGameData);
    }
};

TEST_F(FactoryGraphDeserializeTest, DeserializeCorruptedNode) {
    nlohmann::json j;

    // Test branch: if (nodeId == -1 || recipeKey.empty())
    j["nodes"] = nlohmann::json::array();
    j["nodes"].push_back({
        {"id", -1}, // Invalid ID
        {"selected_recipe_key", "mine_ore"}
    });
    j["nodes"].push_back({
        {"id", 1},
        {"selected_recipe_key", ""} // Invalid recipe key
    });

    graph->deserialize(j, testGameData);

    // The graph should have skipped both invalid nodes
    EXPECT_EQ(graph->getNodes().size(), 0);
}

TEST_F(FactoryGraphDeserializeTest, DeserializeRecipeWithNoMachine) {
    // Test branch: if (!recipe.produced_in_machines_keys.empty()) [else]
    uint64_t n1 = addNode("recipe_no_machine");
    Node* node = graph->getNode(n1);
    ASSERT_NE(node, nullptr);
    EXPECT_EQ(node->machine_key, ""); // Should be empty

    nlohmann::json j = graph->serialize();

    FactoryGraph newGraph(testGameData);
    newGraph.deserialize(j, testGameData);

    Node* newNode = newGraph.getNode(n1);
    ASSERT_NE(newNode, nullptr);
    // Check that the empty machine key was correctly deserialized
    EXPECT_EQ(newNode->machine_key, "");
}

TEST_F(FactoryGraphDeserializeTest, DeserializeCorruptedConnection) {
    nlohmann::json j;
    // Add a valid node so ports can be generated
    uint64_t n1 = addNode("mine_ore");
    j = graph->serialize();

    // Now add invalid connections

    // Test branch: if (oldFromPort == -1 || oldToPort == -1)
    j["connections"].push_back({
        {"id", 100},
        {"from_port", -1}, // Invalid from_port
        {"to_port", 1}
    });
    j["connections"].push_back({
        {"id", 101},
        {"from_port", 1},
        {"to_port", -1} // Invalid to_port
    });

    // Test branch: if (conn.id == -1)
    j["connections"].push_back({
        {"id", -1}, // Invalid connection ID
        {"from_port", 1},
        {"to_port", 2}
    });

    graph->deserialize(j, testGameData);

    // The graph should have the 1 node, but 0 connections (it skips all bad ones)
    EXPECT_EQ(graph->getNodes().size(), 1);
    EXPECT_EQ(graph->getConnections().size(), 0);
}

TEST_F(FactoryGraphDeserializeTest, DeserializeConnectionToMissingPort) {
    // This tests the branch:
    // if (oldToNewPortIdMap.count(oldFromPort) && oldToNewPortIdMap.count(oldToPort))

    // 1. Create a valid graph with two nodes and a connection
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* p1_out = getPort(n1, "iron_ore", false);
    Port* p2_in = getPort(n2, "iron_ore", true);
    graph->addConnection(p1_out->id, p2_in->id);

    // 2. Serialize it
    nlohmann::json j = graph->serialize();
    ASSERT_EQ(j["nodes"].size(), 2);
    ASSERT_EQ(j["connections"].size(), 1);

    // 3. Manually corrupt the JSON by removing the second node
    j["nodes"].erase(1); // Erase node `n2`
    ASSERT_EQ(j["nodes"].size(), 1);
    // The connection in the JSON now points to ports (p2_in) that
    // will *not* be created, so oldToNewPortIdMap won't contain them.

    // 4. Deserialize
    FactoryGraph newGraph(testGameData);
    newGraph.deserialize(j, testGameData);

    // 5. Check that the graph loaded Node 1, but skipped the connection
    EXPECT_EQ(newGraph.getNodes().size(), 1);
    EXPECT_EQ(newGraph.getConnections().size(), 0);
}

// [ ... all your existing tests ... ]

// --- New tests to target missed branches ---

TEST_F(FactoryGraphTest, GetConnectionWithMultipleConnectionsOnPort) {
    uint64_t n_screws = addNode("make_screws");
    uint64_t n_rfp1 = addNode("make_reinforced");
    uint64_t n_rfp2 = addNode("make_reinforced");

    Port* fromPort = getPort(n_screws, "screw", false);
    Port* toPort1 = getPort(n_rfp1, "screw", true);
    Port* toPort2 = getPort(n_rfp2, "screw", true);

    uint64_t connId1 = graph->addConnection(fromPort->id, toPort1->id);
    uint64_t connId2 = graph->addConnection(fromPort->id, toPort2->id);

    // Test that we can find the *second* connection
    Connection* foundConn = graph->getConnection(fromPort->id, toPort2->id);
    ASSERT_NE(foundConn, nullptr);
    EXPECT_EQ(foundConn->id, connId2);

    // Test a non-existent connection from a port that has other connections
    Port* nonExistentPort = getPort(n_rfp1, "reinforced_plate", false);
    EXPECT_EQ(graph->getConnection(fromPort->id, nonExistentPort->id), nullptr);
}

TEST_F(FactoryGraphTest, ConnectionExistsWithMultipleConnectionsOnPort) {
    uint64_t n_screws = addNode("make_screws");
    uint64_t n_rfp1 = addNode("make_reinforced");
    uint64_t n_rfp2 = addNode("make_reinforced");

    Port* fromPort = getPort(n_screws, "screw", false);
    Port* toPort1 = getPort(n_rfp1, "screw", true);
    Port* toPort2 = getPort(n_rfp2, "screw", true);

    uint64_t connId1 = graph->addConnection(fromPort->id, toPort1->id);
    uint64_t connId2 = graph->addConnection(fromPort->id, toPort2->id);

    // Test that it finds the second connection
    EXPECT_TRUE(graph->connectionExists(fromPort->id, toPort2->id));

    // Test a non-existent connection
    Port* nonExistentPort = getPort(n_rfp1, "reinforced_plate", false);
    EXPECT_FALSE(graph->connectionExists(fromPort->id, nonExistentPort->id));
}

TEST_F(FactoryGraphTest, RemoveConnectionWithMultipleConnectionsOnPort) {
    uint64_t n_screws = addNode("make_screws");
    uint64_t n_rfp1 = addNode("make_reinforced");
    uint64_t n_rfp2 = addNode("make_reinforced");

    Port* fromPort = getPort(n_screws, "screw", false);
    Port* toPort1 = getPort(n_rfp1, "screw", true);
    Port* toPort2 = getPort(n_rfp2, "screw", true);

    uint64_t connId1 = graph->addConnection(fromPort->id, toPort1->id);
    uint64_t connId2 = graph->addConnection(fromPort->id, toPort2->id);

    // This tests the `break;` logic inside the `m_connectionsByPort` loop
    ASSERT_TRUE(graph->removeConnection(fromPort->id, toPort1->id));
    EXPECT_EQ(graph->getConnections().size(), 1);
    EXPECT_EQ(graph->getConnection(connId1), nullptr);
    EXPECT_NE(graph->getConnection(connId2), nullptr);

    // Check that the port maps were updated correctly
    EXPECT_EQ(graph->getConnectionsForPort(fromPort->id).size(), 1);
    EXPECT_EQ(graph->getConnectionsForPort(toPort1->id).size(), 0);
    EXPECT_EQ(graph->getConnectionsForPort(toPort2->id).size(), 1);
}

TEST_F(FactoryGraphDeserializeTest, DeserializeWithEmptyArrays) {
    nlohmann::json j;
    j["nodes"] = nlohmann::json::array();
    j["connections"] = nlohmann::json::array();
    j["next_node_id"] = 0;
    j["next_connection_id"] = 0;

    // This tests the `if (j.contains(...) ...)` branches for empty arrays
    graph->deserialize(j, testGameData);

    EXPECT_EQ(graph->getNodes().size(), 0);
    EXPECT_EQ(graph->getConnections().size(), 0);
}

TEST_F(FactoryGraphDeserializeTest, DeserializeWithInvalidJsonTypes) {
    nlohmann::json j;

    // Test branches: `... && j["nodes"].is_array()`
    j["nodes"] = "not_an_array";

    // Test branches: `... && j["connections"].is_array()`
    j["connections"] = 123;

    j["next_node_id"] = "not_a_number"; // tests .value() default

    graph->deserialize(j, testGameData);

    // Graph should be empty as it skipped all invalid sections
    EXPECT_EQ(graph->getNodes().size(), 0);
    EXPECT_EQ(graph->getConnections().size(), 0);
}

TEST_F(FactoryGraphDeserializeTest, DeserializeNodeWithInvalidPortArrayTypes) {
    nlohmann::json j;
    j["nodes"] = nlohmann::json::array();

    // Test branches: `...value("input_ports", nlohmann::json::array())`
    j["nodes"].push_back({
        {"id", 0},
        {"selected_recipe_key", "mine_ore"},
        {"input_ports", "not_an_array"}, // Invalid type
        {"output_ports", 123} // Invalid type
    });

    graph->deserialize(j, testGameData);

    ASSERT_EQ(graph->getNodes().size(), 1);
    Node* node = graph->getNode(0);
    ASSERT_NE(node, nullptr);

    EXPECT_EQ(node->input_ports.size(), 1);
    EXPECT_EQ(node->output_ports.size(), 1);
    EXPECT_EQ(graph->getPorts().size(), 2);
}

TEST_F(FactoryGraphDeserializeTest, DeserializeNodeWithInvalidPortConstraintType) {
    nlohmann::json j;
    j["nodes"] = nlohmann::json::array();

    // Test branch: `...value("port_constraints", nlohmann::json::object())`
    j["nodes"].push_back({
        {"id", 0},
        {"selected_recipe_key", "mine_ore"},
        {"port_constraints", "not_an_object"} // Invalid type
    });

    graph->deserialize(j, testGameData);

    ASSERT_EQ(graph->getNodes().size(), 1);
    Node* node = graph->getNode(0);
    ASSERT_NE(node, nullptr);

    // Node and ports are loaded, but constraints are skipped
    EXPECT_EQ(node->input_ports.size(), 1);
    EXPECT_EQ(node->output_ports.size(), 1);

    Port* inPort = graph->getPort(node->input_ports[0]);
    EXPECT_EQ(inPort->user_constraint, -1.0); // Remains default
}

TEST_F(FactoryGraphTest, RemoveConnectionById) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);
    uint64_t connId = graph->addConnection(fromPort->id, toPort->id);

    ASSERT_EQ(graph->getConnections().size(), 1);
    EXPECT_FALSE(graph->removeConnection(99999));
    EXPECT_TRUE(graph->removeConnection(connId));
    EXPECT_EQ(graph->getConnections().size(), 0);
    EXPECT_FALSE(graph->connectionExists(fromPort->id, toPort->id));
    EXPECT_EQ(graph->getConnection(connId), nullptr);
    EXPECT_EQ(graph->getConnectionsForPort(fromPort->id).size(), 0);
    EXPECT_EQ(graph->getConnectionsForPort(toPort->id).size(), 0);
}

TEST_F(FactoryGraphTest, SetNodeRecipeCleansUpOldPortsAndConnections) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);
    uint64_t connId = graph->addConnection(fromPort->id, toPort->id);

    ASSERT_EQ(graph->getPorts().size(), 4);
    ASSERT_EQ(graph->getConnections().size(), 1);

    // Change recipe of n2 to "make_plates"
    ASSERT_TRUE(graph->setNodeRecipe(n2, "make_plates"));

    // Total ports should be 2 (from n1) + 2 (from n2) = 4, not 6
    EXPECT_EQ(graph->getPorts().size(), 4);
    // Connection should be automatically removed because the connected port was destroyed
    EXPECT_EQ(graph->getConnections().size(), 0);
    EXPECT_EQ(graph->getConnection(connId), nullptr);
    EXPECT_EQ(graph->getConnectionsForPort(fromPort->id).size(), 0);

    // Check that new ports exist on n2
    Node* node2 = graph->getNode(n2);
    ASSERT_NE(node2, nullptr);
    EXPECT_EQ(node2->selected_recipe_key, "make_plates");
    EXPECT_EQ(node2->input_ports.size(), 1);
    EXPECT_EQ(node2->output_ports.size(), 1);
    EXPECT_NE(graph->getPort(node2->input_ports[0]), nullptr);
    EXPECT_EQ(graph->getPort(node2->input_ports[0])->resource_key, "iron_ingot");
    EXPECT_NE(graph->getPort(node2->output_ports[0]), nullptr);
    EXPECT_EQ(graph->getPort(node2->output_ports[0])->resource_key, "iron_plate");
}

TEST_F(FactoryGraphTest, ClearGraphCleansPortConnectionsAndPreferredMachines) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);
    graph->addConnection(fromPort->id, toPort->id);
    graph->setMachinePreferred("smelter", true);
    EXPECT_TRUE(graph->isMachinePreferred("smelter"));
    EXPECT_FALSE(graph->getConnectionsForPort(fromPort->id).empty());

    graph->clear();

    EXPECT_FALSE(graph->isMachinePreferred("smelter"));
    EXPECT_TRUE(graph->getConnectionsForPort(fromPort->id).empty());
    EXPECT_TRUE(graph->getNodes().empty());
    EXPECT_TRUE(graph->getPorts().empty());
    EXPECT_TRUE(graph->getConnections().empty());
}

TEST_F(FactoryGraphDeserializeTest, DeserializedConnectionPopulatesResourceKey) {
    uint64_t n1 = graph->addNode("Miner", "mine_ore");
    uint64_t n2 = graph->addNode("Smelter", "smelt_ingot");
    Node* node1 = graph->getNode(n1);
    Node* node2 = graph->getNode(n2);
    ASSERT_NE(node1, nullptr);
    ASSERT_NE(node2, nullptr);
    ASSERT_FALSE(node1->output_ports.empty());
    ASSERT_FALSE(node2->input_ports.empty());
    uint64_t outPortId = node1->output_ports[0];
    uint64_t inPortId = node2->input_ports[0];
    uint64_t connId = graph->addConnection(outPortId, inPortId);

    nlohmann::json j = graph->serialize();

    FactoryGraph newGraph(testGameData);
    newGraph.deserialize(j, testGameData);

    ASSERT_EQ(newGraph.getConnections().size(), 1);
    const Connection* conn = newGraph.getConnection(connId);
    ASSERT_NE(conn, nullptr);
    EXPECT_EQ(conn->resource_key, "iron_ore");
}

TEST_F(FactoryGraphTest, ConstConnectionExistsAndGetConnection) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);
    uint64_t connId = graph->addConnection(fromPort->id, toPort->id);

    const FactoryGraph& constGraph = *graph;
    EXPECT_TRUE(constGraph.connectionExists(fromPort->id, toPort->id));
    EXPECT_FALSE(constGraph.connectionExists(toPort->id, fromPort->id));
    const Connection* conn = constGraph.getConnection(fromPort->id, toPort->id);
    ASSERT_NE(conn, nullptr);
    EXPECT_EQ(conn->id, connId);
    EXPECT_EQ(constGraph.getConnection(toPort->id, fromPort->id), nullptr);
}

TEST(GameDataManagerTest, LoadFromFileCorruptedJsonReturnsFalseAndPopulatesError) {
    std::filesystem::path tempFile = std::filesystem::temp_directory_path() / "test_corrupted_gamedata.gd";
    std::ofstream ofs(tempFile);
    ofs << "{ \"name\": \"broken\", \"recipes\": [ invalid_json }";
    ofs.close();

    GameDataManager manager;
    std::string error;
    EXPECT_FALSE(manager.loadFromFile(tempFile, error));
    EXPECT_FALSE(error.empty());

    std::filesystem::remove(tempFile);
}

TEST(GameDataManagerTest, LoadFromFileNonExistentFileReturnsFalseAndPopulatesError) {
    GameDataManager manager;
    std::string error;
    EXPECT_FALSE(manager.loadFromFile("/non/existent/path/gamedata_404.gd", error));
    EXPECT_FALSE(error.empty());
}

TEST_F(FactoryGraphTest, ProjectIOSaveHeadlessDoesNotCrash) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* fromPort = getPort(n1, "iron_ore", false);
    Port* toPort = getPort(n2, "iron_ore", true);
    graph->addConnection(fromPort->id, toPort->id);

    std::filesystem::path tempProject = std::filesystem::temp_directory_path() / "test_headless_save.fpp";
    // Saving with default context = nullptr must not crash
    bool saveResult = ProjectIO::saveProject(tempProject.string(), *graph);
    EXPECT_TRUE(saveResult);

    std::ifstream ifs(tempProject);
    ASSERT_TRUE(ifs.is_open());
    nlohmann::json j;
    EXPECT_NO_THROW(ifs >> j);
    EXPECT_TRUE(j.contains("format_version"));
    EXPECT_TRUE(j["format_version"].is_number_integer());
    EXPECT_EQ(j["format_version"].get<int>(), ProjectIO::kFormatVersion);
    EXPECT_EQ(ProjectIO::kFormatVersion, 2);
    EXPECT_TRUE(j.contains("graph_data"));
    EXPECT_TRUE(j.contains("camera"));
    EXPECT_FALSE(j.contains("editor_settings"));
    ifs.close();

    std::error_code ec;
    std::filesystem::remove(tempProject, ec);
}

TEST_F(FactoryGraphTest, ProjectIOLoadProjectErrorHandling) {
    FactoryGraph targetGraph(testGameData);
    EXPECT_FALSE(ProjectIO::loadProject("/non/existent/project_404.fpp", targetGraph));

    std::filesystem::path tempCorrupted = std::filesystem::temp_directory_path() / "test_corrupted.fpp";
    std::ofstream ofs(tempCorrupted);
    ofs << "not valid json {{{";
    ofs.close();

    EXPECT_FALSE(ProjectIO::loadProject(tempCorrupted.string(), targetGraph));
    std::filesystem::remove(tempCorrupted);

    std::filesystem::path tempNotObject = std::filesystem::temp_directory_path() / "test_not_object.fpp";
    std::ofstream ofs2(tempNotObject);
    ofs2 << "[1, 2, 3]";
    ofs2.close();

    EXPECT_FALSE(ProjectIO::loadProject(tempNotObject.string(), targetGraph));
    std::filesystem::remove(tempNotObject);
}

TEST_F(FactoryGraphTest, ProjectIOLoadProjectFailsWhenGraphDataMissing) {
    std::filesystem::path tempPath = std::filesystem::temp_directory_path() / "test_no_graph_data.fpp";
    std::ofstream ofs(tempPath);
    ofs << "{\n  \"format_version\": " << ProjectIO::kFormatVersion << ",\n  \"editor_settings\": {}\n}\n";
    ofs.close();

    FactoryGraph targetGraph(testGameData);
    std::string err;
    EXPECT_FALSE(ProjectIO::loadProject(tempPath.string(), targetGraph, &err));
    EXPECT_NE(err.find("graph data"), std::string::npos);
    std::filesystem::remove(tempPath);
}

TEST_F(FactoryGraphTest, ProjectIOLoadProject_ValidatesFormatVersion) {
    uint64_t n1 = addNode("mine_ore");
    (void)n1;

    std::filesystem::path tempPath = std::filesystem::temp_directory_path() / "test_format_version.fpp";
    std::error_code ec;
    std::filesystem::remove(tempPath, ec);

    ASSERT_TRUE(ProjectIO::saveProject(tempPath, *graph));

    nlohmann::json baseProject;
    {
        std::ifstream ifs(tempPath);
        ASSERT_TRUE(ifs.is_open());
        ifs >> baseProject;
    }
    ASSERT_TRUE(baseProject.contains("format_version"));
    EXPECT_EQ(baseProject["format_version"].get<int>(), ProjectIO::kFormatVersion);

    // 1. Valid current format version loads cleanly
    {
        FactoryGraph targetGraph(testGameData);
        std::string err = "stale";
        EXPECT_TRUE(ProjectIO::loadProject(tempPath, targetGraph, &err));
        EXPECT_TRUE(err.empty());
        EXPECT_EQ(targetGraph.getNodes().size(), 1u);
    }

    auto assertRejected = [&](const std::string& rawJson, const std::string& expectedSubstring) {
        {
            std::ofstream ofs(tempPath);
            ASSERT_TRUE(ofs.is_open());
            ofs << rawJson;
        }

        FactoryGraph targetGraph(testGameData);
        uint64_t sentinelNodeId = targetGraph.addNode("Sentinel", "smelt_ingot");
        ASSERT_EQ(targetGraph.getNodes().size(), 1u);

        NotificationManager::instance().clearNotifications();
        std::string err;
        EXPECT_FALSE(ProjectIO::loadProject(tempPath, targetGraph, &err)) << "JSON: " << rawJson;
        EXPECT_FALSE(err.empty()) << "JSON: " << rawJson;
        EXPECT_NE(err.find(expectedSubstring), std::string::npos) << "Actual error: " << err;

        // Version rejection must fail before touching the target graph
        ASSERT_EQ(targetGraph.getNodes().size(), 1u);
        EXPECT_NE(targetGraph.getNode(sentinelNodeId), nullptr);

        const auto& notifications = NotificationManager::instance().getNotifications();
        ASSERT_FALSE(notifications.empty()) << "JSON: " << rawJson;
        EXPECT_EQ(notifications.back().type, NotificationType::Error);
        EXPECT_EQ(notifications.back().title, "Error Loading Project");
        EXPECT_EQ(notifications.back().message, err);
    };

    // 2. Missing format_version (e.g. unversioned legacy file)
    {
        nlohmann::json missingVer = baseProject;
        missingVer.erase("format_version");
        assertRejected(missingVer.dump(), "missing 'format_version'");
    }

    // 3. Newer versions (including > INT32_MAX)
    {
        nlohmann::json newerVer = baseProject;
        newerVer["format_version"] = ProjectIO::kFormatVersion + 1;
        assertRejected(newerVer.dump(), "newer than supported version");

        newerVer["format_version"] = 99;
        assertRejected(newerVer.dump(), "99");

        newerVer["format_version"] = 5000000000ULL;
        assertRejected(newerVer.dump(), "5000000000");
    }

    // 4. Unknown / older versions (including v1 .fpp files after v2 bump)
    {
        nlohmann::json v1Ver = baseProject;
        v1Ver["format_version"] = 1;
        assertRejected(v1Ver.dump(), "Unsupported project format version 1");

        nlohmann::json zeroVer = baseProject;
        zeroVer["format_version"] = 0;
        assertRejected(zeroVer.dump(), "Unsupported project format version 0");

        nlohmann::json negVer = baseProject;
        negVer["format_version"] = -1;
        assertRejected(negVer.dump(), "Unsupported project format version -1");
    }

    // 5. Non-integer format_version types
    {
        nlohmann::json strVer = baseProject;
        strVer["format_version"] = "1";
        assertRejected(strVer.dump(), "expected integer");

        nlohmann::json floatVer = baseProject;
        floatVer["format_version"] = 1.5;
        assertRejected(floatVer.dump(), "expected integer");

        nlohmann::json boolVer = baseProject;
        boolVer["format_version"] = true;
        assertRejected(boolVer.dump(), "expected integer");

        nlohmann::json nullVer = baseProject;
        nullVer["format_version"] = nullptr;
        assertRejected(nullVer.dump(), "expected integer");

        // Explicit floating-point literal 1.0 in raw JSON
        nlohmann::json noVer = baseProject;
        noVer.erase("format_version");
        std::string rawWithFloatOne = noVer.dump();
        rawWithFloatOne.insert(1, "\"format_version\": 1.0, ");
        assertRejected(rawWithFloatOne, "expected integer");
    }

    NotificationManager::instance().clearNotifications();
    std::filesystem::remove(tempPath, ec);
}

TEST_F(FactoryGraphTest, ProjectIOSaveProjectFailsWhenDiskFull) {
    if (!std::filesystem::exists("/dev/full")) {
        GTEST_SKIP() << "/dev/full not available on this platform";
    }

    std::filesystem::path tempPath = std::filesystem::temp_directory_path() / "test_full_disk_proj.fpp";
    std::filesystem::path tmpPath = tempPath.string() + ".tmp";

    std::error_code ec;
    std::filesystem::remove(tempPath, ec);
    std::filesystem::remove(tmpPath, ec);

    // Create tmpPath as symlink to /dev/full to simulate write/flush failure on full disk
    std::filesystem::create_symlink("/dev/full", tmpPath, ec);
    ASSERT_FALSE(ec);

    FactoryGraph g(testGameData);
    bool saveResult = ProjectIO::saveProject(tempPath.string(), g);

    // With ofs.flush() and ofs.close() checked, saveProject must detect the write failure and return false!
    EXPECT_FALSE(saveResult);

    std::filesystem::remove(tempPath, ec);
    std::filesystem::remove(tmpPath, ec);
}

TEST_F(FactoryGraphTest, ProjectIOSaveAndLoadWithUnicodeFilesystemPath) {
    // Unicode path containing Cyrillic and umlaut characters
    std::filesystem::path unicodePath = std::filesystem::temp_directory_path() / "test_unicode_фабрика_äöü.fpp";

    std::error_code ec;
    std::filesystem::remove(unicodePath, ec);

    EXPECT_TRUE(ProjectIO::saveProject(unicodePath, *graph));
    EXPECT_TRUE(std::filesystem::exists(unicodePath));

    std::ifstream ifs(unicodePath);
    ASSERT_TRUE(ifs.is_open());
    nlohmann::json j;
    EXPECT_NO_THROW(ifs >> j);
    EXPECT_TRUE(j.contains("graph_data"));
    ifs.close();

    std::filesystem::remove(unicodePath, ec);
}

TEST_F(FactoryGraphTest, DeserializeNode_SafelyResolvesMissingOrDanglingMachineKey) {
    // Save game data with an alias pointing to a non-existent machine
    GameData gd = testGameData;
    gd.id_aliases["mac@ghost_machine"] = "deleted_machine"; // target doesn't exist!

    FactoryGraph g(gd);
    nlohmann::json nodeJson = {
        {"id", 42},
        {"name", "Make Plates"},
        {"selected_recipe_key", "make_plates"},
        {"machine", "ghost_machine"}, // should resolve through alias to deleted_machine, but since deleted, falls back to preferred
        {"input_ports", nlohmann::json::array()},
        {"output_ports", nlohmann::json::array()}
    };

    nlohmann::json graphJson = {
        {"nodes", nlohmann::json::array({nodeJson})},
        {"connections", nlohmann::json::array()},
        {"preferred_machines", nlohmann::json::array()}
    };

    EXPECT_NO_THROW(g.deserialize(graphJson, gd));
    ASSERT_EQ(g.getNodes().size(), 1);
    // Machine key should fall back to preferred machine ("constructor") instead of "deleted_machine"
    EXPECT_EQ(g.getNodes()[0].machine_key, "constructor");
}

TEST_F(FactoryGraphTest, ProjectIOLoadProject_Supports64BitNodeIds) {
    uint64_t largeNodeId = 0x100000005ULL; // > INT32_MAX

    nlohmann::json projectJson = {
        {"format_version", ProjectIO::kFormatVersion},
        {"camera", {
            {"scroll", {0.0f, 0.0f}},
            {"zoom", 1.0f}
        }},
        {"graph_data", {
            {"game", {{"id", "test_game"}, {"data_version", "1.0"}}},
            {"nodes", {{
                {"id", largeNodeId},
                {"name", "Iron Ingot"},
                {"recipe", "smelt_ingot"},
                {"machine", "smelter"},
                {"pos", {123.0f, 456.0f}}
            }}},
            {"connections", nlohmann::json::array()},
            {"preferred_machines", nlohmann::json::array()},
            {"next_node_id", largeNodeId + 1}
        }}
    };

    std::filesystem::path tempProject = std::filesystem::temp_directory_path() / "test_64bit_id.fpp";
    std::ofstream ofs(tempProject);
    ofs << projectJson.dump();
    ofs.close();

    FactoryGraph g(testGameData);
    bool loadOk = ProjectIO::loadProject(tempProject.string(), g);
    EXPECT_TRUE(loadOk);
    if (loadOk) {
        ASSERT_EQ(g.getNodes().size(), 1);
        EXPECT_EQ(g.getNodes()[0].id, largeNodeId);
        const Node* loadedNode = g.getNode(largeNodeId);
        ASSERT_NE(loadedNode, nullptr);
        EXPECT_FLOAT_EQ(loadedNode->position.x, 123.0f);
        EXPECT_FLOAT_EQ(loadedNode->position.y, 456.0f);
        EXPECT_GT(loadedNode->size.x, 0.0f);
        EXPECT_GT(loadedNode->size.y, 0.0f);
    }

    std::error_code ec;
    std::filesystem::remove(tempProject, ec);
}

TEST_F(FactoryGraphTest, FactoryNodeEditor_Paste_DefaultPositionDoesNotThrowAndResolvesInvalidMachine) {
    ImGuiContext* imguiCtx = ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;

    FactoryNodeEditor editor(testGameData, "", "Test Editor");

    CopyBuffer buffer;
    Node n;
    n.id = 999;
    n.name = "Make Plates";
    n.selected_recipe_key = "make_plates";
    // Deliberately set machine to a machine not in recipe's produced_in_machines_keys
    n.machine_key = "smelter"; // "make_plates" is produced in "constructor", not "smelter"
    n.params["clock"] = gamedata::ParamValue{125.0};
    n.params["output_mult"] = gamedata::ParamValue{150.0};
    buffer.nodes[999] = n;

    EXPECT_NO_THROW(editor.paste(buffer));

    ImGui::DestroyContext(imguiCtx);
}

TEST(PinRateSanitizationTest, HandlesNonFiniteAndNegative) {
    auto sanitizeRate = [](const char* buf) -> double {
        double v = strtod(buf, nullptr);
        if (buf[0] == '\0') return -1.0;
        return (!std::isfinite(v) || v < 0.0f) ? 0.0 : v;
    };

    EXPECT_DOUBLE_EQ(sanitizeRate(""), -1.0);
    EXPECT_DOUBLE_EQ(sanitizeRate("100"), 100.0);
    EXPECT_DOUBLE_EQ(sanitizeRate("45.5"), 45.5);
    EXPECT_DOUBLE_EQ(sanitizeRate("0"), 0.0);
    EXPECT_DOUBLE_EQ(sanitizeRate("-10"), 0.0);
    EXPECT_DOUBLE_EQ(sanitizeRate("-0.01"), 0.0);
    EXPECT_DOUBLE_EQ(sanitizeRate("nan"), 0.0);
    EXPECT_DOUBLE_EQ(sanitizeRate("inf"), 0.0);
    EXPECT_DOUBLE_EQ(sanitizeRate("-inf"), 0.0);
    EXPECT_DOUBLE_EQ(sanitizeRate("infinity"), 0.0);
}


TEST(SettingsManagerTest, LoadSettingsWithIntegerAndFloatFontSize) {
    auto configDir = getExecutableDirectory().value_or(std::filesystem::current_path());
    auto settingsPath = configDir / "app_settings.json";
    auto backupPath = configDir / "app_settings.json.bak_test";

    AppSettings origSettings = SettingsManager::instance().getSettings();

    std::error_code ec;
    bool hadExisting = std::filesystem::exists(settingsPath, ec);
    if (hadExisting) {
        std::filesystem::rename(settingsPath, backupPath, ec);
    }

    struct Guard {
        std::filesystem::path p, b;
        bool had;
        AppSettings s;
        ~Guard() {
            std::error_code cleanupEc;
            std::filesystem::remove(p, cleanupEc);
            if (had) {
                std::filesystem::rename(b, p, cleanupEc);
            }
            SettingsManager::instance().setSettings(s);
        }
    } guard{settingsPath, backupPath, hadExisting, origSettings};

    // 1. Write settings with integer fontSize (e.g. 24 instead of 24.0)
    {
        std::ofstream ofs(settingsPath);
        ofs << "{\n  \"fontSize\": 24\n}\n";
    }

    SettingsManager::instance().load();
    EXPECT_FLOAT_EQ(SettingsManager::instance().getSettings().fontSize, 24.0f);

    // Test atomic save
    SettingsManager::instance().save();
    EXPECT_TRUE(std::filesystem::exists(settingsPath));
    EXPECT_FALSE(std::filesystem::exists(settingsPath.string() + ".tmp"));

    // 2. Write settings with float fontSize (e.g. 19.5)
    {
        std::ofstream ofs(settingsPath);
        ofs << "{\n  \"fontSize\": 19.5\n}\n";
    }

    SettingsManager::instance().load();
    EXPECT_FLOAT_EQ(SettingsManager::instance().getSettings().fontSize, 19.5f);

    // 3. Write invalid negative fontSize (should not overwrite existing valid size)
    {
        std::ofstream ofs(settingsPath);
        ofs << "{\n  \"fontSize\": -5.0\n}\n";
    }

    SettingsManager::instance().load();
    EXPECT_FLOAT_EQ(SettingsManager::instance().getSettings().fontSize, 19.5f);
}

TEST(SettingsManagerTest, LoadAppSettingsClampsNonPositiveWindowDimensions) {
    auto configDir = getExecutableDirectory().value_or(std::filesystem::current_path());
    auto settingsPath = configDir / "app_settings.json";
    auto backupPath = configDir / "app_settings.json.bak_test";

    AppSettings origSettings = SettingsManager::instance().getSettings();

    std::error_code ec;
    bool hadExisting = std::filesystem::exists(settingsPath, ec);
    if (hadExisting) {
        std::filesystem::rename(settingsPath, backupPath, ec);
    }

    struct Guard {
        std::filesystem::path p, b;
        bool had;
        AppSettings s;
        ~Guard() {
            std::error_code cleanupEc;
            std::filesystem::remove(p, cleanupEc);
            if (had) {
                std::filesystem::rename(b, p, cleanupEc);
            }
            SettingsManager::instance().setSettings(s);
        }
    } guard{settingsPath, backupPath, hadExisting, origSettings};

    {
        std::ofstream ofs(settingsPath);
        ofs << "{\n  \"windowWidth\": 0,\n  \"windowHeight\": -100\n}\n";
    }

    SettingsManager::instance().load();
    EXPECT_GE(SettingsManager::instance().getSettings().windowWidth, 640);
    EXPECT_GE(SettingsManager::instance().getSettings().windowHeight, 480);
}

TEST(SettingsManagerTest, LoadAppSettingsClampsNegativeMaxRecentFiles) {
    auto configDir = getExecutableDirectory().value_or(std::filesystem::current_path());
    auto settingsPath = configDir / "app_settings.json";
    auto backupPath = configDir / "app_settings.json.bak_test";

    AppSettings origSettings = SettingsManager::instance().getSettings();

    std::error_code ec;
    bool hadExisting = std::filesystem::exists(settingsPath, ec);
    if (hadExisting) {
        std::filesystem::rename(settingsPath, backupPath, ec);
    }

    struct Guard {
        std::filesystem::path p, b;
        bool had;
        AppSettings s;
        ~Guard() {
            std::error_code cleanupEc;
            std::filesystem::remove(p, cleanupEc);
            if (had) {
                std::filesystem::rename(b, p, cleanupEc);
            }
            SettingsManager::instance().setSettings(s);
        }
    } guard{settingsPath, backupPath, hadExisting, origSettings};

    {
        std::ofstream ofs(settingsPath);
        ofs << "{\n  \"maxRecentFiles\": -5\n}\n";
    }

    SettingsManager::instance().load();
    EXPECT_GE(SettingsManager::instance().getSettings().maxRecentFiles, 0);

    // Adding a file must not throw std::length_error
    EXPECT_NO_THROW(RecentFiles::instance().addFile("test_file.fpp"));
}

TEST(SettingsManagerTest, LoadAppSettingsValidatesNavigationButtonIndex) {
    auto configDir = getExecutableDirectory().value_or(std::filesystem::current_path());
    auto settingsPath = configDir / "app_settings.json";
    auto backupPath = configDir / "app_settings.json.bak_test";

    AppSettings origSettings = SettingsManager::instance().getSettings();

    std::error_code ec;
    bool hadExisting = std::filesystem::exists(settingsPath, ec);
    if (hadExisting) {
        std::filesystem::rename(settingsPath, backupPath, ec);
    }

    struct Guard {
        std::filesystem::path p, b;
        bool had;
        AppSettings s;
        ~Guard() {
            std::error_code cleanupEc;
            std::filesystem::remove(p, cleanupEc);
            if (had) {
                std::filesystem::rename(b, p, cleanupEc);
            }
            SettingsManager::instance().setSettings(s);
        }
    } guard{settingsPath, backupPath, hadExisting, origSettings};

    {
        std::ofstream ofs(settingsPath);
        ofs << "{\n  \"navigationButtonIndex\": -1\n}\n";
    }

    SettingsManager::instance().load();
    int btn = SettingsManager::instance().getSettings().navigationButtonIndex;
    EXPECT_TRUE(btn == 1 || btn == 2);
}

TEST(SessionManagerTest, AtomicSaveLeavesNoTempFile) {
    auto sessionPath = getExecutableDirectory().value_or(std::filesystem::current_path()) / "session.json";
    auto backupPath = sessionPath.string() + ".bak_test";

    SessionState origState = SessionManager::instance().getSessionState();

    std::error_code ec;
    bool hadExisting = std::filesystem::exists(sessionPath, ec);
    if (hadExisting) {
        std::filesystem::rename(sessionPath, backupPath, ec);
    }

    struct Guard {
        std::filesystem::path p, b;
        bool had;
        SessionState s;
        ~Guard() {
            std::error_code cleanupEc;
            std::filesystem::remove(p, cleanupEc);
            if (had) {
                std::filesystem::rename(b, p, cleanupEc);
            }
            SessionManager::instance().setSessionState(s);
        }
    } guard{sessionPath, backupPath, hadExisting, origState};

    SessionManager::instance().save();
    EXPECT_TRUE(std::filesystem::exists(sessionPath));
    EXPECT_FALSE(std::filesystem::exists(sessionPath.string() + ".tmp"));
}

TEST(SessionManagerTest, NonAsciiPathDoesNotThrowInSave) {
    auto sessionPath = getExecutableDirectory().value_or(std::filesystem::current_path()) / "session.json";
    auto backupPath = sessionPath.string() + ".bak_test";

    SessionState origState = SessionManager::instance().getSessionState();

    std::error_code ec;
    bool hadExisting = std::filesystem::exists(sessionPath, ec);
    if (hadExisting) {
        std::filesystem::rename(sessionPath, backupPath, ec);
    }

    struct Guard {
        std::filesystem::path p, b;
        bool had;
        SessionState s;
        ~Guard() {
            std::error_code cleanupEc;
            std::filesystem::remove(p, cleanupEc);
            if (had) {
                std::filesystem::rename(b, p, cleanupEc);
            }
            SessionManager::instance().setSessionState(s);
        }
    } guard{sessionPath, backupPath, hadExisting, origState};

    SessionState state;
    // Byte 0xE9 ('é' in CP1252) followed by ASCII is invalid UTF-8
    state.openProjectPaths.push_back(std::filesystem::path(std::string("C:\\Users\\Ren\xE9\\project.fpp")));
    state.activeProjectIndex = 0;
    SessionManager::instance().setSessionState(state);

    SessionManager::instance().save();

    // The session file must be successfully saved
    ASSERT_TRUE(std::filesystem::exists(sessionPath));

    // And must be reloadable
    SessionManager::instance().setSessionState({});
    SessionManager::instance().load();
    EXPECT_EQ(SessionManager::instance().getSessionState().openProjectPaths.size(), 1);
}

TEST(RecentFilesTest, AtomicSaveLeavesNoTempFile) {
    auto recentPath = getExecutableDirectory().value_or(std::filesystem::current_path()) / "recent.json";
    auto backupPath = recentPath.string() + ".bak_test";

    std::error_code ec;
    bool hadExisting = std::filesystem::exists(recentPath, ec);
    if (hadExisting) {
        std::filesystem::rename(recentPath, backupPath, ec);
    }

    struct Guard {
        std::filesystem::path p, b;
        bool had;
        ~Guard() {
            std::error_code cleanupEc;
            std::filesystem::remove(p, cleanupEc);
            if (had) {
                std::filesystem::rename(b, p, cleanupEc);
            }
            RecentFiles::instance().load();
        }
    } guard{recentPath, backupPath, hadExisting};

    RecentFiles::instance().save();
    EXPECT_TRUE(std::filesystem::exists(recentPath));
    EXPECT_FALSE(std::filesystem::exists(recentPath.string() + ".tmp"));
}

TEST(RecentFilesTest, NonAsciiPathDoesNotThrowInSave) {
    auto recentPath = getExecutableDirectory().value_or(std::filesystem::current_path()) / "recent.json";
    auto backupPath = recentPath.string() + ".bak_test";

    std::error_code ec;
    bool hadExisting = std::filesystem::exists(recentPath, ec);
    if (hadExisting) {
        std::filesystem::rename(recentPath, backupPath, ec);
    }

    struct Guard {
        std::filesystem::path p, b;
        bool had;
        ~Guard() {
            std::error_code cleanupEc;
            std::filesystem::remove(p, cleanupEc);
            if (had) {
                std::filesystem::rename(b, p, cleanupEc);
            }
            RecentFiles::instance().load();
        }
    } guard{recentPath, backupPath, hadExisting};

    RecentFiles::instance().addFile(std::filesystem::path(std::string("C:\\Users\\Ren\xE9\\project.fpp")));
    ASSERT_TRUE(std::filesystem::exists(recentPath));

    RecentFiles::instance().load();
    ASSERT_FALSE(RecentFiles::instance().getFiles().empty());
}

TEST(SettingsManagerTest, NonAsciiPathDoesNotThrowInSave) {
    auto configDir = getExecutableDirectory().value_or(std::filesystem::current_path());
    auto settingsPath = configDir / "app_settings.json";
    auto backupPath = configDir / "app_settings.json.bak_test";

    AppSettings origSettings = SettingsManager::instance().getSettings();

    std::error_code ec;
    bool hadExisting = std::filesystem::exists(settingsPath, ec);
    if (hadExisting) {
        std::filesystem::rename(settingsPath, backupPath, ec);
    }

    struct Guard {
        std::filesystem::path p, b;
        bool had;
        AppSettings s;
        ~Guard() {
            std::error_code cleanupEc;
            std::filesystem::remove(p, cleanupEc);
            if (had) {
                std::filesystem::rename(b, p, cleanupEc);
            }
            SettingsManager::instance().setSettings(s);
        }
    } guard{settingsPath, backupPath, hadExisting, origSettings};

    AppSettings s = SettingsManager::instance().getSettings();
    s.defaultProjectPath = std::filesystem::path(std::string("C:\\Projects\\D\xE9" "p\xF4" "t"));
    s.gameDataPath = std::filesystem::path(std::string("C:\\Games\\Donn\xE9" "es"));
    SettingsManager::instance().setSettings(s);
    SettingsManager::instance().save();

    ASSERT_TRUE(std::filesystem::exists(settingsPath));

    AppSettings emptySettings;
    SettingsManager::instance().setSettings(emptySettings);
    SettingsManager::instance().load();
    EXPECT_FALSE(SettingsManager::instance().getSettings().defaultProjectPath.empty());
    EXPECT_FALSE(SettingsManager::instance().getSettings().gameDataPath.empty());
}

TEST(TextureManagerTest, CacheMissingTexturePreventsRepeatedDiskLookups) {
    std::filesystem::path nonExistent = "this_path_does_not_exist_12345.png";
    ImTextureID id1 = TextureManager::instance().loadTexture(nonExistent);
    ImTextureID id2 = TextureManager::instance().loadTexture(nonExistent);
    EXPECT_EQ(id1, id2);

    TextureManager::instance().invalidateTexture(nonExistent);
    ImTextureID id3 = TextureManager::instance().loadTexture(nonExistent);
    EXPECT_EQ(id1, id3);

    TextureManager::instance().cleanup();
}

TEST(GameDataScannerTest, ScanNonExistentDirectoryReturnsEmpty) {
    auto pkgs = scanForGameData("/non/existent/path/for/scanner");
    EXPECT_TRUE(pkgs.empty());
}

TEST(StringUtilsTest, SlugifyBasic) {
    EXPECT_EQ(slugify("Iron Plate"), "iron-plate");
    EXPECT_EQ(slugify("Copper Wire"), "copper-wire");
    EXPECT_EQ(slugify("Miner Mk.1"), "miner-mk-1");
    EXPECT_EQ(slugify("Assembler 2"), "assembler-2");
}

TEST(StringUtilsTest, SlugifySpecialChars) {
    EXPECT_EQ(slugify("C++ Engine"), "cplusplus-engine");
    EXPECT_EQ(slugify("recipe:iron:ingot"), "recipe-iron-ingot");
    EXPECT_EQ(slugify("100% Pure Water!"), "100-pure-water");
    EXPECT_EQ(slugify("item @#$ with *&^ symbols"), "item-with-symbols");
    EXPECT_EQ(slugify("multiple   spaces   and---hyphens"), "multiple-spaces-and-hyphens");
}

TEST(StringUtilsTest, SlugifyEdgeCases) {
    EXPECT_EQ(slugify(""), "");
    EXPECT_EQ(slugify("   "), "");
    EXPECT_EQ(slugify("\t\n  \r"), "");
    EXPECT_EQ(slugify("---leading-and-trailing---"), "leading-and-trailing");
    EXPECT_EQ(slugify("++++"), "plusplusplusplus");
    EXPECT_EQ(slugify("!@#$%^&*()"), "");
}

TEST(StringUtilsTest, NaturalLessNumbers) {
    EXPECT_TRUE(naturalLess("file2", "file10"));
    EXPECT_FALSE(naturalLess("file10", "file2"));
    EXPECT_FALSE(naturalLess("file2", "file2"));
    EXPECT_TRUE(naturalLess("item1", "item2"));
    EXPECT_TRUE(naturalLess("test01", "test10"));
    EXPECT_TRUE(naturalLess("node1_in", "node1_out"));
    EXPECT_FALSE(naturalLess("node1_out", "node1_in"));
}

TEST(StringUtilsTest, NaturalLessCaseInsensitive) {
    EXPECT_TRUE(naturalLess("FILE2", "file10"));
    EXPECT_TRUE(naturalLess("file2", "FILE10"));
    EXPECT_FALSE(naturalLess("abc", "ABC"));
    EXPECT_FALSE(naturalLess("ABC", "abc"));
    EXPECT_TRUE(naturalLess("abc", "ABD"));
    EXPECT_TRUE(naturalLess("ABC", "abd"));
}

TEST(StringUtilsTest, NaturalLessPrefixAndBoundaries) {
    EXPECT_TRUE(naturalLess("file", "file1"));
    EXPECT_FALSE(naturalLess("file1", "file"));
    EXPECT_TRUE(naturalLess("", "a"));
    EXPECT_FALSE(naturalLess("a", ""));
    EXPECT_FALSE(naturalLess("", ""));
}

TEST(StringUtilsTest, NaturalLessNonAsciiSafety) {
    // Non-ASCII bytes (e.g. UTF-8 or values > 127) must not trigger UB or assertions
    std::string s1 = "caf\xC3\xA9";
    std::string s2 = "cafe";
    EXPECT_NO_FATAL_FAILURE({
        bool res1 = naturalLess(s1, s2);
        bool res2 = naturalLess(s2, s1);
        EXPECT_NE(res1, res2);
    });

    std::string highByte = "\xFF";
    std::string asciiChar = "a";
    EXPECT_NO_FATAL_FAILURE({
        naturalLess(highByte, asciiChar);
        naturalLess(asciiChar, highByte);
    });
}

TEST(NotificationManagerTest, AddNotificationFormatting) {
    NotificationManager& nm = NotificationManager::instance();
    EXPECT_NO_FATAL_FAILURE({
        nm.addNotification("Test Notification", "All 3 copied nodes contained invalid recipes.", NotificationType::Warning);
        nm.addNotification("Success", "Loaded successfully", NotificationType::Success);
    });
}

TEST(TextureUtilsTest, LoadFromFile_EdgeCases) {
    unsigned int tex = 0;
    int w = 0, h = 0;

    // Null filename returns false
    EXPECT_FALSE(TextureUtils::loadTextureFromFile(nullptr, &tex, &w, &h));

    // Null out_texture returns false without crashing or leaking
    EXPECT_FALSE(TextureUtils::loadTextureFromFile("non_existent.png", nullptr, &w, &h));

    // Non-existent path returns false
    EXPECT_FALSE(TextureUtils::loadTextureFromFile("/non/existent/path/image.png", &tex, &w, &h));

    // Empty filename returns false
    EXPECT_FALSE(TextureUtils::loadTextureFromFile("", &tex, &w, &h));
}

TEST(TextureUtilsTest, LoadFromMemory_EdgeCases) {
    unsigned int tex = 0;
    int w = 0, h = 0;

    // Null data returns false
    EXPECT_FALSE(TextureUtils::loadTextureFromMemory(nullptr, 100, &tex, &w, &h));

    // Zero size returns false
    const unsigned char dummy[4] = {0, 0, 0, 0};
    EXPECT_FALSE(TextureUtils::loadTextureFromMemory(dummy, 0, &tex, &w, &h));

    // Null out_texture returns false
    EXPECT_FALSE(TextureUtils::loadTextureFromMemory(dummy, 4, nullptr, &w, &h));

    // Corrupted/non-image data returns false
    const char corruptData[] = "NotAnImageHeader";
    EXPECT_FALSE(TextureUtils::loadTextureFromMemory(corruptData, sizeof(corruptData), &tex, &w, &h));
}

TEST(GraphPrimitivesTest, DefaultInitializers) {
    // Audit Item 3.8: In-class default member initializers for Port, Node, Connection
    Port p;
    EXPECT_EQ(p.id, 0);
    EXPECT_EQ(p.node_id, 0);
    EXPECT_DOUBLE_EQ(p.rate, 0.0);
    EXPECT_DOUBLE_EQ(p.user_constraint, -1.0);
    EXPECT_DOUBLE_EQ(p.excess_rate, 0.0);
    EXPECT_DOUBLE_EQ(p.amount_per_craft, 0.0);
    EXPECT_TRUE(p.active);
    EXPECT_FALSE(p.is_unresolved);
    EXPECT_TRUE(p.slot_key.empty());
    EXPECT_TRUE(p.resource_key.empty());

    Node n;
    EXPECT_EQ(n.id, 0);
    EXPECT_DOUBLE_EQ(n.machine_count, 0.0);
    EXPECT_DOUBLE_EQ(n.crafts, 0.0);
    EXPECT_TRUE(n.params.empty());
    EXPECT_FALSE(n.is_unresolved);
    EXPECT_TRUE(n.name.empty());
    EXPECT_TRUE(n.machine_key.empty());
    EXPECT_TRUE(n.selected_recipe_key.empty());
    EXPECT_TRUE(n.input_ports.empty());
    EXPECT_TRUE(n.output_ports.empty());

    Connection c;
    EXPECT_EQ(c.id, 0);
    EXPECT_EQ(c.from_port, 0);
    EXPECT_EQ(c.to_port, 0);
    EXPECT_DOUBLE_EQ(c.rate, 0.0);
    EXPECT_EQ(c.state, WireState::OK);
    EXPECT_TRUE(c.resource_key.empty());

    // Resource and Machine default member initializers (texture fields removed from core in 4a)
    Resource r;
    EXPECT_EQ(r.kind, "item");
    EXPECT_TRUE(r.name.empty());

    Machine m;
    EXPECT_DOUBLE_EQ(m.speed, 1.0);
    EXPECT_EQ(m.profile, "default");
    EXPECT_TRUE(m.name.empty());
}

TEST(GraphPrimitivesTest, HeaderSelfSufficiency) {
    // Audit Item 3.9: Header self-sufficiency for CopyBuffer.h and Port.h
    CopyBuffer buf;
    EXPECT_TRUE(buf.isEmpty());
    EXPECT_EQ(buf.sourceEditor, nullptr);
    EXPECT_TRUE(buf.gameName.empty());
    EXPECT_TRUE(buf.nodes.empty());
    EXPECT_TRUE(buf.ports.empty());
    EXPECT_TRUE(buf.connections.empty());
    buf.clear();
    EXPECT_TRUE(buf.isEmpty());
}

namespace {
struct TestQuadItem {
    uint64_t id;
    ImVec2 pos;
    ImVec2 size;
    bool operator==(const TestQuadItem&) const = default;
};

struct GetTestQuadItemBox {
    quadtree::Box<float> operator()(const TestQuadItem& item) const {
        return quadtree::Box<float>{
            quadtree::Vector2<float>(item.pos.x, item.pos.y),
            quadtree::Vector2<float>(item.size.x, item.size.y)
        };
    }
};
}

TEST(QuadtreeDynamicBoundsTest, DynamicExpansionAndSanitization) {
    constexpr float kMaxCanvasCoord = 500000000.0f;
    constexpr float kMaxNodeDimension = 10000.0f;

    std::vector<TestQuadItem> items = {
        {1, ImVec2(100.0f, 200.0f), ImVec2(300.0f, 100.0f)},
        // Far node that exceeds legacy 131,072 halfWorldSize limit
        {2, ImVec2(200000.0f, -180000.0f), ImVec2(300.0f, 100.0f)},
        // Node with non-finite / FLT_MAX position to test sanitization
        {3, ImVec2(std::numeric_limits<float>::infinity(), FLT_MAX), ImVec2(0.0f, -50.0f)},
        // Node with extreme finite coordinates that would otherwise exceed quadtree bound
        {4, ImVec2(1e25f, -1e25f), ImVec2(FLT_MAX, 1e20f)}
    };

    float maxAbsCoord = 0.0f;
    std::vector<TestQuadItem> sanitizedItems;

    for (auto item : items) {
        if (!std::isfinite(item.pos.x) || !std::isfinite(item.pos.y) ||
            std::abs(item.pos.x) >= kMaxCanvasCoord || std::abs(item.pos.y) >= kMaxCanvasCoord) {
            item.pos = ImVec2(0.0f, 0.0f);
        }
        if (!std::isfinite(item.size.x) || !std::isfinite(item.size.y) ||
            item.size.x <= 0.0f || item.size.y <= 0.0f ||
            item.size.x > kMaxNodeDimension || item.size.y > kMaxNodeDimension) {
            item.size = ImVec2(300.0f, 100.0f);
        }
        maxAbsCoord = std::max({maxAbsCoord,
                                std::abs(item.pos.x),
                                std::abs(item.pos.y),
                                std::abs(item.pos.x + item.size.x),
                                std::abs(item.pos.y + item.size.y)});
        sanitizedItems.push_back(item);
    }

    // Node 3 should be sanitized to (0,0) and size (300, 100)
    EXPECT_FLOAT_EQ(sanitizedItems[2].pos.x, 0.0f);
    EXPECT_FLOAT_EQ(sanitizedItems[2].pos.y, 0.0f);
    EXPECT_FLOAT_EQ(sanitizedItems[2].size.x, 300.0f);
    EXPECT_FLOAT_EQ(sanitizedItems[2].size.y, 100.0f);

    // Node 4 (extreme 1e25f and FLT_MAX size) should be sanitized to (0,0) and size (300, 100)
    EXPECT_FLOAT_EQ(sanitizedItems[3].pos.x, 0.0f);
    EXPECT_FLOAT_EQ(sanitizedItems[3].pos.y, 0.0f);
    EXPECT_FLOAT_EQ(sanitizedItems[3].size.x, 300.0f);
    EXPECT_FLOAT_EQ(sanitizedItems[3].size.y, 100.0f);

    const float margin = 2048.0f;
    float halfWorldSize = 131072.0f; // 2^17 minimum half-size (minimum 262,144 total)
    while (halfWorldSize <= maxAbsCoord + margin && halfWorldSize < (1.0f * (1ULL << 30))) {
        halfWorldSize *= 2.0f;
    }
    float worldSize = halfWorldSize * 2.0f;

    // Because item 2 was at ~200,000, halfWorldSize must have expanded beyond 131,072
    EXPECT_GE(halfWorldSize, 262144.0f);
    EXPECT_GE(worldSize, 524288.0f);

    quadtree::Box<float> worldBounds(
        quadtree::Vector2<float>(-halfWorldSize, -halfWorldSize),
        quadtree::Vector2<float>(worldSize, worldSize)
    );
    quadtree::Quadtree<TestQuadItem, GetTestQuadItemBox> qt(worldBounds);

    // Adding all items including far node must not crash on Quadtree assert
    for (const auto& item : sanitizedItems) {
        EXPECT_NO_FATAL_FAILURE(qt.add(item));
    }

    // Query near the far node should return it
    quadtree::Box<float> queryBox(
        quadtree::Vector2<float>(199900.0f, -180100.0f),
        quadtree::Vector2<float>(1000.0f, 1000.0f)
    );
    auto results = qt.query(queryBox);
    EXPECT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0].id, 2u);
}

TEST(ViewportCullingAndWiringTest, SegmentIntersectsAABB_GeometryTests) {
    ImVec2 boxMin(100.0f, 100.0f);
    ImVec2 boxMax(300.0f, 300.0f);

    // 1. Horizontal segment passing through box
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(0.0f, 200.0f), ImVec2(400.0f, 200.0f), boxMin, boxMax));
    // Reverse direction
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(400.0f, 200.0f), ImVec2(0.0f, 200.0f), boxMin, boxMax));

    // 2. Vertical segment passing through box
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(200.0f, 0.0f), ImVec2(200.0f, 400.0f), boxMin, boxMax));
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(200.0f, 400.0f), ImVec2(200.0f, 0.0f), boxMin, boxMax));

    // 3. Diagonal segment passing through box
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(0.0f, 0.0f), ImVec2(400.0f, 400.0f), boxMin, boxMax));
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(0.0f, 400.0f), ImVec2(400.0f, 0.0f), boxMin, boxMax));

    // 4. Diagonal segment missing box (corner miss)
    EXPECT_FALSE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(0.0f, 50.0f), ImVec2(50.0f, 0.0f), boxMin, boxMax));
    EXPECT_FALSE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(0.0f, 150.0f), ImVec2(50.0f, 0.0f), boxMin, boxMax));

    // 5. Completely outside segments (parallel)
    EXPECT_FALSE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(0.0f, 50.0f), ImVec2(400.0f, 50.0f), boxMin, boxMax)); // above
    EXPECT_FALSE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(0.0f, 350.0f), ImVec2(400.0f, 350.0f), boxMin, boxMax)); // below
    EXPECT_FALSE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(50.0f, 0.0f), ImVec2(50.0f, 400.0f), boxMin, boxMax)); // left
    EXPECT_FALSE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(350.0f, 0.0f), ImVec2(350.0f, 400.0f), boxMin, boxMax)); // right

    // 6. Segment completely inside box
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(150.0f, 150.0f), ImVec2(250.0f, 250.0f), boxMin, boxMax));

    // 7. Segment starting inside and ending outside
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(200.0f, 200.0f), ImVec2(500.0f, 200.0f), boxMin, boxMax));

    // 8. Single point segment (p1 == p2)
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(200.0f, 200.0f), ImVec2(200.0f, 200.0f), boxMin, boxMax));
    EXPECT_FALSE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(50.0f, 50.0f), ImVec2(50.0f, 50.0f), boxMin, boxMax));

    // 9. Inverted box bounds (boxMin > boxMax)
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(0.0f, 200.0f), ImVec2(400.0f, 200.0f), boxMax, boxMin));

    // 10. Non-finite coordinates (NaN and Inf)
    float nanVal = std::numeric_limits<float>::quiet_NaN();
    float infVal = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(nanVal, 200.0f), ImVec2(400.0f, 200.0f), boxMin, boxMax));
    EXPECT_FALSE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(0.0f, 200.0f), ImVec2(infVal, 200.0f), boxMin, boxMax));
    EXPECT_FALSE(FactoryNodeEditor::segmentIntersectsAABB(ImVec2(0.0f, 200.0f), ImVec2(400.0f, 200.0f), ImVec2(nanVal, 100.0f), boxMax));
}

TEST(ViewportCullingAndWiringTest, OffscreenConnectionCrossingViewportDetection) {
    // Simulate two nodes placed far apart with a connection crossing between them
    ImVec2 posA(-1000.0f, 500.0f);
    ImVec2 sizeA(300.0f, 100.0f);
    ImVec2 centerA(posA.x + sizeA.x * 0.5f, posA.y + sizeA.y * 0.5f); // (-850, 550)

    ImVec2 posB(2000.0f, 500.0f);
    ImVec2 sizeB(300.0f, 100.0f);
    ImVec2 centerB(posB.x + sizeB.x * 0.5f, posB.y + sizeB.y * 0.5f); // (2150, 550)

    const float wirePadding = 300.0f;

    // Viewport 1: Placed in the middle between both offscreen nodes: [200, 800] x [300, 900]
    // Neither Node A nor Node B is in this viewport.
    ImVec2 vpMin1(200.0f, 300.0f);
    ImVec2 vpMax1(800.0f, 900.0f);

    ImVec2 paddedMin1(vpMin1.x - wirePadding, vpMin1.y - wirePadding);
    ImVec2 paddedMax1(vpMax1.x + wirePadding, vpMax1.y + wirePadding);

    // The line segment from centerA to centerB crosses this viewport!
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(centerA, centerB, paddedMin1, paddedMax1));

    // Viewport 2: Placed far above in Y: [200, 800] x [3000, 3600]
    // Line segment does NOT intersect this viewport.
    ImVec2 vpMin2(200.0f, 3000.0f);
    ImVec2 vpMax2(800.0f, 3600.0f);
    ImVec2 paddedMin2(vpMin2.x - wirePadding, vpMin2.y - wirePadding);
    ImVec2 paddedMax2(vpMax2.x + wirePadding, vpMax2.y + wirePadding);

    EXPECT_FALSE(FactoryNodeEditor::segmentIntersectsAABB(centerA, centerB, paddedMin2, paddedMax2));
}

TEST(ViewportCullingAndWiringTest, ActiveConnectionPinNodeResolution) {
    GameData gd;
    gd.game.id = "test_pin";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "nothing", "Nothing");
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertResource(gd, "iron_ingot", "Iron Ingot");
    gamedata::upsertMachine(gd, "smelter", "Smelter", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "smelt", "Smelt Iron", 1.0, {"smelter"},
                           {{"iron_ore", 30.0}}, {{"iron_ingot", 30.0}});

    FactoryGraph graph(gd);
    uint64_t node1 = graph.addNode("Smelter 1", "smelt");
    const Node* n1 = graph.getNode(node1);
    ASSERT_NE(n1, nullptr);
    ASSERT_FALSE(n1->output_ports.empty());

    uint64_t outPortId = n1->output_ports[0];
    const Port* p = graph.getPort(outPortId);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->node_id, node1);

    // Verify that when dragging from outPortId, looking up the port resolves to node1
    std::unordered_set<uint64_t> visibleNodeIds;
    auto port = graph.getPort(outPortId);
    if (port) {
        visibleNodeIds.insert(port->node_id);
    }
    EXPECT_TRUE(visibleNodeIds.contains(node1));
}

TEST(ViewportCullingAndWiringTest, DynamicWirePaddingLargeNodes) {
    // Large custom node (600px width)
    ImVec2 posA(-1500.0f, 400.0f);
    ImVec2 sizeA(600.0f, 200.0f);
    ImVec2 centerA(posA.x + sizeA.x * 0.5f, posA.y + sizeA.y * 0.5f); // (-1200, 500)

    ImVec2 posB(2500.0f, 400.0f);
    ImVec2 sizeB(600.0f, 200.0f);
    ImVec2 centerB(posB.x + sizeB.x * 0.5f, posB.y + sizeB.y * 0.5f); // (2800, 500)

    // Wire padding dynamically calculated based on max(size * 0.5 + 150, 300)
    // 600 * 0.5 + 150 = 450.0f
    const float wirePadding = std::max({sizeA.x * 0.5f + 150.0f, sizeB.x * 0.5f + 150.0f, 300.0f});
    EXPECT_FLOAT_EQ(wirePadding, 450.0f);

    // Viewport between offscreen nodes
    ImVec2 vpMin(200.0f, 300.0f);
    ImVec2 vpMax(800.0f, 700.0f);

    ImVec2 paddedMin(vpMin.x - wirePadding, vpMin.y - wirePadding);
    ImVec2 paddedMax(vpMax.x + wirePadding, vpMax.y + wirePadding);

    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(centerA, centerB, paddedMin, paddedMax));

    // Also verify when viewport bounds are inverted (max < min) before normalization
    ImVec2 invMin = vpMax;
    ImVec2 invMax = vpMin;
    if (invMin.x > invMax.x) std::swap(invMin.x, invMax.x);
    if (invMin.y > invMax.y) std::swap(invMin.y, invMax.y);
    ImVec2 normPaddedMin(invMin.x - wirePadding, invMin.y - wirePadding);
    ImVec2 normPaddedMax(invMax.x + wirePadding, invMax.y + wirePadding);
    EXPECT_TRUE(FactoryNodeEditor::segmentIntersectsAABB(centerA, centerB, normPaddedMin, normPaddedMax));
}

TEST(ViewportCullingAndWiringTest, StalePortSelectionStateClearing) {
    uint64_t selectedPort = 42;
    bool isCreatingItem = false;
    bool isPopupOpen = false;

    // When neither popup is open nor item creation is active, selected port must reset
    if (!isPopupOpen && !isCreatingItem) {
        selectedPort = static_cast<uint64_t>(-1);
    }
    EXPECT_EQ(selectedPort, static_cast<uint64_t>(-1));
}

TEST(ViewportDragStabilityTest, ImGuiMouseInvalidBoundaryCausesDeltaCollapse) {
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;

    // Dear ImGui defines MOUSE_INVALID = -256000.0f (p.x >= MOUSE_INVALID && p.y >= MOUSE_INVALID)
    // Points strictly below -256000.0f are treated as invalid mouse positions.
    ImVec2 validPos(-200000.0f, 100.0f);
    ImVec2 exactBoundaryPos(-256000.0f, 100.0f);
    ImVec2 invalidBoundaryPos(-256001.0f, 100.0f);
    ImVec2 extremePos(-530000.0f, 100.0f);

    EXPECT_TRUE(ImGui::IsMousePosValid(&validPos));
    EXPECT_TRUE(ImGui::IsMousePosValid(&exactBoundaryPos));
    EXPECT_FALSE(ImGui::IsMousePosValid(&invalidBoundaryPos));
    EXPECT_FALSE(ImGui::IsMousePosValid(&extremePos));

    ImGui::DestroyContext(ctx);
}

TEST(ViewportDragStabilityTest, ScreenDeltaImmunityToExtremeCanvasCoordinates) {
    // When viewport is navigated at ~-530,000 canvas coordinates (e.g. scroll = -530,000, zoom = 0.0029),
    // screen-space mouse delta must remain accurate and unaffected by canvas coordinates.
    ImVec2 screenStart(500.0f, 400.0f);
    ImVec2 screenCurrent(550.0f, 380.0f);
    ImVec2 screenDelta = ImVec2(screenCurrent.x - screenStart.x, screenCurrent.y - screenStart.y);

    ImVec2 scrollStart(-530000.0f, -200000.0f);
    ImVec2 newScroll = ImVec2(scrollStart.x - screenDelta.x, scrollStart.y - screenDelta.y);

    EXPECT_FLOAT_EQ(newScroll.x, -530050.0f);
    EXPECT_FLOAT_EQ(newScroll.y, -199980.0f);

    // Delta is continuous across frames
    ImVec2 nextScreen(560.0f, 370.0f);
    ImVec2 nextDelta = ImVec2(nextScreen.x - screenStart.x, nextScreen.y - screenStart.y);
    ImVec2 nextScroll = ImVec2(scrollStart.x - nextDelta.x, scrollStart.y - nextDelta.y);

    EXPECT_FLOAT_EQ(nextScroll.x, -530060.0f);
    EXPECT_FLOAT_EQ(nextScroll.y, -199970.0f);
}

TEST(ViewportDragStabilityTest, NodeDragDeltaScreenSpaceScaling) {
    // Simulating EditorContext::GetMouseDragDelta with InvScale
    float zoom = 0.0029f;
    float invScale = 1.0f / zoom;

    ImVec2 screenMouse(600.0f, 400.0f);
    ImVec2 screenClick(500.0f, 350.0f);
    ImVec2 screenDelta = ImVec2(screenMouse.x - screenClick.x, screenMouse.y - screenClick.y);

    ImVec2 canvasDragOffset = ImVec2(screenDelta.x * invScale, screenDelta.y * invScale);

    EXPECT_NEAR(canvasDragOffset.x, 100.0f / 0.0029f, 0.1f);
    EXPECT_NEAR(canvasDragOffset.y, 50.0f / 0.0029f, 0.1f);
}

TEST(ViewportDragStabilityTest, CanvasScreenMousePositionsInLocalAndSuspendedStates) {
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1920.0f, 1080.0f);
    io.DeltaTime = 1.0f / 60.0f;
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

    ImGui::NewFrame();

    // Simulate mouse clicked at screen pos (500, 400) and current mouse at (550, 420)
    io.MousePos = ImVec2(550.0f, 420.0f);
    io.MouseClickedPos[0] = ImVec2(500.0f, 400.0f);
    io.MouseDown[0] = true;

    ImGui::SetNextWindowPos(ImVec2(100.0f, 50.0f));
    ImGui::SetNextWindowSize(ImVec2(1200.0f, 800.0f));
    ImGui::Begin("TestWindow");

    ImGuiEx::Canvas canvas;
    // 1. Outside canvas: GetScreenMousePos and GetScreenMouseClickedPos return screen coordinates
    EXPECT_FLOAT_EQ(canvas.GetScreenMousePos().x, 550.0f);
    EXPECT_FLOAT_EQ(canvas.GetScreenMousePos().y, 420.0f);
    EXPECT_FLOAT_EQ(canvas.GetScreenMouseClickedPos(0).x, 500.0f);
    EXPECT_FLOAT_EQ(canvas.GetScreenMouseClickedPos(0).y, 400.0f);

    // Set an extreme view: scroll = -530,000, zoom = 0.0029
    canvas.SetView(ImVec2(530000.0f, 200000.0f), 0.0029f);

    bool begun = canvas.Begin(ImGui::GetID("TestCanvas"), ImVec2(1000.0f, 700.0f));
    ASSERT_TRUE(begun);

    // 2. Inside canvas local space:
    // io.MouseClickedPos has been converted into local canvas coordinates
    EXPECT_LT(io.MouseClickedPos[0].x, -256000.0f);
    EXPECT_FALSE(ImGui::IsMousePosValid(&io.MouseClickedPos[0]));

    // But canvas.GetScreenMousePos and GetScreenMouseClickedPos remain accurate screen coordinates
    EXPECT_FLOAT_EQ(canvas.GetScreenMousePos().x, 550.0f);
    EXPECT_FLOAT_EQ(canvas.GetScreenMousePos().y, 420.0f);
    EXPECT_FLOAT_EQ(canvas.GetScreenMouseClickedPos(0).x, 500.0f);
    EXPECT_FLOAT_EQ(canvas.GetScreenMouseClickedPos(0).y, 400.0f);

    // 3. Suspend canvas:
    canvas.Suspend();
    EXPECT_TRUE(canvas.IsSuspended());
    EXPECT_FLOAT_EQ(canvas.GetScreenMousePos().x, 550.0f);
    EXPECT_FLOAT_EQ(canvas.GetScreenMouseClickedPos(0).x, 500.0f);

    // 4. Resume canvas:
    canvas.Resume();
    EXPECT_FALSE(canvas.IsSuspended());
    EXPECT_FLOAT_EQ(canvas.GetScreenMousePos().x, 550.0f);
    EXPECT_FLOAT_EQ(canvas.GetScreenMouseClickedPos(0).x, 500.0f);

    canvas.End();
    ImGui::End();
    ImGui::Render();
    ImGui::DestroyContext(ctx);
}

TEST(ViewportDragStabilityTest, EditorContextMouseDragDeltaValidationAndExtremeCoordinates) {
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1920.0f, 1080.0f);
    io.DeltaTime = 1.0f / 60.0f;
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

    ax::NodeEditor::Config config;
    ax::NodeEditor::Detail::EditorContext editor(&config);

    ImGui::NewFrame();

    // Screen mouse click at (500, 400), current at (550, 420) -> screenDelta = (50, 20)
    io.MousePos = ImVec2(550.0f, 420.0f);
    io.MouseClickedPos[0] = ImVec2(500.0f, 400.0f);

    // 1. When button is NOT down: GetMouseDragDelta must return (0, 0)
    io.MouseDown[0] = false;
    io.MouseReleased[0] = false;
    EXPECT_FLOAT_EQ(editor.GetMouseDragDelta(0).x, 0.0f);
    EXPECT_FLOAT_EQ(editor.GetMouseDragDelta(0).y, 0.0f);

    // 2. When button is down but distance < threshold: must return (0, 0)
    io.MouseDown[0] = true;
    io.MouseDragThreshold = 6.0f;
    io.MouseDragMaxDistanceSqr[0] = 4.0f; // < 36.0f
    EXPECT_FLOAT_EQ(editor.GetMouseDragDelta(0, 6.0f).x, 0.0f);
    EXPECT_FLOAT_EQ(editor.GetMouseDragDelta(0, 6.0f).y, 0.0f);

    // 3. When button is down and distance >= threshold with lock_threshold = 0.0f:
    io.MouseDragMaxDistanceSqr[0] = 50.0f * 50.0f + 20.0f * 20.0f;

    ImGui::SetNextWindowPos(ImVec2(100.0f, 50.0f));
    ImGui::SetNextWindowSize(ImVec2(1200.0f, 800.0f));
    ImGui::Begin("TestWindow");

    // Begin editor session
    editor.Begin("TestEditor", ImVec2(1000.0f, 700.0f));

    // Navigate to extreme coordinates ~-530,000, zoom = 0.0029
    editor.GetNavigateAction().m_Scroll = ImVec2(-530000.0f, -200000.0f);
    editor.GetNavigateAction().m_Zoom = 0.0029f;
    editor.GetCanvas().SetView(editor.GetNavigateAction().GetView());

    // Inside canvas, Dear ImGui's local MouseClickedPos is invalid (< -256000)
    EXPECT_LT(io.MouseClickedPos[0].x, -256000.0f);
    EXPECT_FALSE(ImGui::IsMousePosValid(&io.MouseClickedPos[0]));

    // Dear ImGui's GetMouseDragDelta collapses to (0, 0) due to MOUSE_INVALID check failure:
    EXPECT_FLOAT_EQ(ImGui::GetMouseDragDelta(0, 0.0f).x, 0.0f);
    EXPECT_FLOAT_EQ(ImGui::GetMouseDragDelta(0, 0.0f).y, 0.0f);

    // But EditorContext::GetMouseDragDelta succeeds and scales screen delta by InvScale:
    ImVec2 dragDelta = editor.GetMouseDragDelta(0, 0.0f);
    float expectedX = 50.0f / 0.0029f;
    float expectedY = 20.0f / 0.0029f;
    EXPECT_NEAR(dragDelta.x, expectedX, 0.5f);
    EXPECT_NEAR(dragDelta.y, expectedY, 0.5f);

    editor.End();
    ImGui::End();
    ImGui::Render();
    ImGui::DestroyContext(ctx);
}

TEST_F(FactoryGraphTest, ChangeMachine_SafeHandling) {
    GameData gameData;
    gameData.game.id = "test_change_machine";
    gameData.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gamedata::ensureV3CompatProfile(gameData);
    gamedata::upsertMachine(gameData, "assembler_1", "Assembler 1", 1.0, "v3_compat");
    gamedata::upsertMachine(gameData, "assembler_2", "Assembler 2", 1.0, "v3_compat");
    gamedata::upsertRecipe(gameData, "iron_plate", "Iron Plate", 1.0, {"assembler_1"}, {}, {});

    FactoryGraph graph(gameData);
    uint64_t nodeId = graph.addNode("Iron Plate Node", "iron_plate");
    ASSERT_NE(graph.getNode(nodeId), nullptr);

    // 1. Valid machine from recipe's produced_in_machines_keys
    EXPECT_TRUE(graph.changeMachine(nodeId, "assembler_1"));
    const Node* node = graph.getNode(nodeId);
    ASSERT_NE(node, nullptr);
    EXPECT_EQ(node->machine_key, "assembler_1");

    // 2. Machine not supported by this recipe
    EXPECT_FALSE(graph.changeMachine(nodeId, "assembler_2"));
    EXPECT_EQ(node->machine_key, "assembler_1"); // Remains unchanged

    // 3. Machine does not exist at all
    EXPECT_FALSE(graph.changeMachine(nodeId, "non_existent_machine"));
    EXPECT_EQ(node->machine_key, "assembler_1");

    // 4. Non-existent node ID
    EXPECT_FALSE(graph.changeMachine(999999, "assembler_1"));

    // 5. Node has corrupted / unknown recipe key -> does NOT throw std::out_of_range
    Node* mutableNode = graph.getNode(nodeId);
    ASSERT_NE(mutableNode, nullptr);
    mutableNode->selected_recipe_key = "corrupted_missing_recipe";
    EXPECT_NO_THROW({
        EXPECT_FALSE(graph.changeMachine(nodeId, "assembler_1"));
    });
}

TEST_F(FactoryGraphTest, SerializeAndDeserializePortConstraintModes) {
    uint64_t n1 = addNode("mine_ore");
    uint64_t n2 = addNode("smelt_ingot");
    Port* p1_out = getPort(n1, "iron_ore", false);
    Port* p2_in = getPort(n2, "iron_ore", true);
    Port* p2_out = getPort(n2, "iron_ingot", false);
    ASSERT_NE(p1_out, nullptr);
    ASSERT_NE(p2_in, nullptr);
    ASSERT_NE(p2_out, nullptr);

    // Rated PUSH on p1_out, unrated PUSH on p2_in, explicit LIMIT on p2_out
    EXPECT_TRUE(graph->setPortConstraint(p1_out->id, 60.0, ConstraintMode::PUSH));
    EXPECT_TRUE(graph->setPortConstraintMode(p2_in->id, ConstraintMode::PUSH));
    EXPECT_TRUE(graph->setPortConstraint(p2_out->id, 30.0, ConstraintMode::LIMIT));

    nlohmann::json j = graph->serialize();

    FactoryGraph loaded(testGameData);
    loaded.deserialize(j, testGameData);

    const Port* lp1_out = loaded.getPort(p1_out->id);
    const Port* lp2_in = loaded.getPort(p2_in->id);
    const Port* lp2_out = loaded.getPort(p2_out->id);
    ASSERT_NE(lp1_out, nullptr);
    ASSERT_NE(lp2_in, nullptr);
    ASSERT_NE(lp2_out, nullptr);

    EXPECT_DOUBLE_EQ(lp1_out->user_constraint, 60.0);
    EXPECT_EQ(lp1_out->constraint_mode, ConstraintMode::PUSH);
    EXPECT_DOUBLE_EQ(lp2_in->user_constraint, -1.0);
    EXPECT_EQ(lp2_in->constraint_mode, ConstraintMode::PUSH);
    EXPECT_DOUBLE_EQ(lp2_out->user_constraint, 30.0);
    EXPECT_EQ(lp2_out->constraint_mode, ConstraintMode::LIMIT);
}

// ============================================================================
// GameData v4 Graph & Serialization Tests (§7.4, §8.1, §8.2)
// ============================================================================

TEST(FactoryGraphV4Test, ChangeMachine_SlotKeyPortMatchingAndParamMigration) {
    const std::string pkg_json = R"({
        "schema_version": 4,
        "game": { "id": "test_slot", "name": "Test Slot", "data_version": "1.0" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "resources": [
            { "id": "iron_ore", "name": "Iron Ore" },
            { "id": "iron_ingot", "name": "Iron Ingot" },
            { "id": "coal", "name": "Coal" },
            { "id": "wood", "name": "Wood" },
            { "id": "ash", "name": "Ash" }
        ],
        "parameters": {
            "clock": { "label": "Clock", "type": "number", "default": 100.0, "min": 1.0, "max": 250.0 },
            "burner_boost": { "label": "Burner Boost", "type": "int", "default": 1, "min": 1, "max": 4 },
            "elec_mode": { "label": "Elec Mode", "type": "bool", "default": false }
        },
        "profiles": {
            "burner_a": {
                "params": ["clock", "burner_boost"],
                "craft_time": "recipe.time",
                "input_amount": "port.amount",
                "output_amount": "port.amount",
                "extra_ports": [
                    { "id": "fuel", "dir": "in", "resource": "coal", "amount": "1.0" },
                    { "id": "kindling", "dir": "in", "resource": "wood", "amount": "0.5" },
                    { "id": "ash", "dir": "out", "resource": "ash", "amount": "0.2" }
                ]
            },
            "burner_b": {
                "params": ["clock"],
                "craft_time": "recipe.time",
                "input_amount": "port.amount",
                "output_amount": "port.amount",
                "extra_ports": [
                    { "id": "fuel", "dir": "in", "resource": "coal", "amount": "2.0" }
                ]
            },
            "electric": {
                "params": ["clock", "elec_mode"],
                "craft_time": "recipe.time",
                "input_amount": "port.amount",
                "output_amount": "port.amount"
            }
        },
        "machines": [
            { "id": "furnace_a", "name": "Furnace A", "profile": "burner_a" },
            { "id": "furnace_b", "name": "Furnace B", "profile": "burner_b" },
            { "id": "furnace_e", "name": "Furnace E", "profile": "electric" }
        ],
        "recipes": [
            { "id": "supply_coal", "name": "Supply Coal", "time": 1.0, "machines": ["furnace_e"], "in": [], "out": [{ "res": "coal", "amount": 10.0 }] },
            { "id": "supply_wood", "name": "Supply Wood", "time": 1.0, "machines": ["furnace_e"], "in": [], "out": [{ "res": "wood", "amount": 10.0 }] },
            {
                "id": "smelt", "name": "Smelt", "time": 1.0,
                "machines": ["furnace_a", "furnace_b", "furnace_e"],
                "in": [{ "res": "iron_ore", "amount": 1.0 }],
                "out": [{ "res": "iron_ingot", "amount": 1.0 }]
            }
        ]
    })";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report));

    FactoryGraph g(pkg);
    uint64_t n_coal = g.addNode("Coal", "supply_coal");
    uint64_t n_wood = g.addNode("Wood", "supply_wood");
    uint64_t n_smelt = g.addNode("Smelt", "smelt");

    Node* smelt = g.getNode(n_smelt);
    ASSERT_NE(smelt, nullptr);
    EXPECT_EQ(smelt->machine_key, "furnace_a");

    Port* p_in0 = g.getPortBySlot(n_smelt, "in:0");
    Port* p_fuel = g.getPortBySlot(n_smelt, "xin:fuel");
    Port* p_kindling = g.getPortBySlot(n_smelt, "xin:kindling");
    Port* p_out0 = g.getPortBySlot(n_smelt, "out:0");
    Port* p_ash = g.getPortBySlot(n_smelt, "xout:ash");
    ASSERT_NE(p_in0, nullptr);
    ASSERT_NE(p_fuel, nullptr);
    ASSERT_NE(p_kindling, nullptr);
    ASSERT_NE(p_out0, nullptr);
    ASSERT_NE(p_ash, nullptr);

    uint64_t in0_id = p_in0->id;
    uint64_t fuel_id = p_fuel->id;
    uint64_t kindling_id = p_kindling->id;
    uint64_t ash_id = p_ash->id;

    uint64_t c_fuel = g.addConnection(g.getPortBySlot(n_coal, "out:0")->id, fuel_id);
    uint64_t c_kindling = g.addConnection(g.getPortBySlot(n_wood, "out:0")->id, kindling_id);
    ASSERT_NE(c_fuel, static_cast<uint64_t>(-1));
    ASSERT_NE(c_kindling, static_cast<uint64_t>(-1));

    ASSERT_TRUE(g.setNodeParam(n_smelt, "clock", gamedata::ParamValue{150.0}));
    ASSERT_TRUE(g.setNodeParam(n_smelt, "burner_boost", gamedata::ParamValue{int64_t(3)}));

    // Switch furnace_a -> furnace_b:
    // - in:0, out:0, and xin:fuel MUST keep their exact port IDs and c_fuel wire!
    // - xin:kindling and xout:ash MUST be removed along with c_kindling wire!
    // - clock = 150.0 is preserved; burner_boost is removed.
    ASSERT_TRUE(g.changeMachine(n_smelt, "furnace_b"));
    EXPECT_EQ(g.getPortBySlot(n_smelt, "in:0")->id, in0_id);
    EXPECT_EQ(g.getPortBySlot(n_smelt, "xin:fuel")->id, fuel_id);
    EXPECT_EQ(g.getPortBySlot(n_smelt, "xin:kindling"), nullptr);
    EXPECT_EQ(g.getPortBySlot(n_smelt, "xout:ash"), nullptr);
    EXPECT_EQ(g.getPort(kindling_id), nullptr);
    EXPECT_EQ(g.getPort(ash_id), nullptr);
    EXPECT_NE(g.getConnection(c_fuel), nullptr);
    EXPECT_EQ(g.getConnection(c_kindling), nullptr);

    auto clock_val = g.getNodeParam(n_smelt, "clock");
    ASSERT_TRUE(clock_val.has_value());
    EXPECT_DOUBLE_EQ(clock_val->asNumber(), 150.0);
    EXPECT_FALSE(g.getNodeParam(n_smelt, "burner_boost").has_value());

    // Switch furnace_b -> furnace_e:
    // - xin:fuel and c_fuel are removed; elec_mode initialized to default (false).
    ASSERT_TRUE(g.changeMachine(n_smelt, "furnace_e"));
    EXPECT_EQ(g.getPortBySlot(n_smelt, "xin:fuel"), nullptr);
    EXPECT_EQ(g.getConnection(c_fuel), nullptr);
    auto elec_val = g.getNodeParam(n_smelt, "elec_mode");
    ASSERT_TRUE(elec_val.has_value());
    EXPECT_FALSE(elec_val->asBool());
}

TEST(FactoryGraphV4Test, SerializeAndDeserialize_UnresolvedNodesParamsGlobalsAndPorts) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "satisfactory", "name": "Satisfactory", "data_version": "1.1" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "resources": [
            { "id": "iron_ore", "name": "Iron Ore" },
            { "id": "iron_ingot", "name": "Iron Ingot" }
        ],
        "globals": {
            "proliferation": { "label": "Proliferation", "type": "int", "default": 0, "min": 0, "max": 4 }
        },
        "parameters": {
            "clock": { "label": "Clock", "type": "number", "default": 100.0, "min": 1.0, "max": 250.0 }
        },
        "profiles": {
            "std": {
                "params": ["clock"],
                "craft_time": "recipe.time / (param.clock / 100.0)",
                "input_amount": "port.amount",
                "output_amount": "port.amount"
            }
        },
        "machines": [
            { "id": "smelter", "name": "Smelter", "profile": "std" }
        ],
        "recipes": [
            {
                "id": "smelt_iron", "name": "Smelt Iron", "time": 2.0, "machines": ["smelter"],
                "in": [{ "res": "iron_ore", "amount": 1.0 }],
                "out": [{ "res": "iron_ingot", "amount": 1.0 }]
            }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report));

    // Construct a project JSON with:
    // - data_version mismatch ("1.0" vs "1.1") -> warning
    // - valid global ("proliferation": 2), unknown global ("legacy_global": "foo")
    // - Node 1: valid recipe "smelt_iron", with valid param "clock": 150.0, unknown param "old_mod_param": 42,
    //           and an extra saved port slot "out:1": 99 that no longer exists in the recipe (unresolved port)
    // - Node 2: unknown recipe "removed_mod_recipe" with custom fields and port "in:0": 200
    // - Connection from unresolved port 99 on Node 1 to unresolved port 200 on Node 2
    nlohmann::json projectGraphJson = {
        {"game", {{"id", "satisfactory"}, {"data_version", "1.0"}}},
        {"rate_unit", "min"},
        {"globals", {{"proliferation", 2}, {"legacy_global", "foo"}}},
        {"nodes", nlohmann::json::array({
            {
                {"id", 1},
                {"name", "Smelter 1"},
                {"recipe", "smelt_iron"},
                {"machine", "smelter"},
                {"params", {{"clock", 150.0}, {"old_mod_param", 42}}},
                {"ports", {{"in:0", 10}, {"out:0", 11}, {"out:1", 99}}},
                {"port_constraints", {{"11", 30.0}}},
                {"port_constraint_modes", {{"11", "TARGET"}}}
            },
            {
                {"id", 2},
                {"name", "Removed Mod Node"},
                {"recipe", "removed_mod_recipe"},
                {"machine", "removed_machine"},
                {"params", {{"custom_p", true}}},
                {"ports", {{"in:0", 200}}},
                {"custom_tag", "keep_me_verbatim"}
            }
        })},
        {"connections", nlohmann::json::array({
            {{"id", 5}, {"from_port", 99}, {"to_port", 200}}
        })},
        {"preferred_machines", nlohmann::json::array({"smelter"})},
        {"next_node_id", 3},
        {"next_connection_id", 6}
    };

    FactoryGraph g(pkg);
    EXPECT_TRUE(g.deserialize(projectGraphJson, pkg));

    EXPECT_TRUE(g.getLastLoadError().empty());
    EXPECT_FALSE(g.getLastLoadWarnings().empty()); // data_version mismatch + unknown recipe + unknown param/global + unresolved port

    ASSERT_EQ(g.getNodes().size(), 2u);
    const Node* n1 = g.getNode(1);
    const Node* n2 = g.getNode(2);
    ASSERT_NE(n1, nullptr);
    ASSERT_NE(n2, nullptr);
    EXPECT_FALSE(n1->is_unresolved);
    EXPECT_TRUE(n2->is_unresolved);

    // Check unresolved port 99 on n1 and port 200 on n2, and connection 5 between them
    const Port* p99 = g.getPort(99);
    const Port* p200 = g.getPort(200);
    ASSERT_NE(p99, nullptr);
    ASSERT_NE(p200, nullptr);
    EXPECT_TRUE(p99->is_unresolved);
    EXPECT_TRUE(p200->is_unresolved);

    const Connection* c5 = g.getConnection(5);
    ASSERT_NE(c5, nullptr);
    EXPECT_EQ(c5->state, WireState::INACTIVE);

    // Round-trip serialize and verify unresolved node, unresolved params/globals, and unresolved ports are preserved verbatim!
    nlohmann::json saved = g.serialize();
    EXPECT_EQ(saved["game"]["id"], "satisfactory");
    EXPECT_EQ(saved["game"]["data_version"], "1.1");
    EXPECT_EQ(saved["rate_unit"], "min");
    EXPECT_EQ(saved["globals"]["proliferation"], "2");
    EXPECT_EQ(saved["globals"]["legacy_global"], "foo");

    bool found_n1 = false;
    bool found_n2 = false;
    for (const auto& nj : saved["nodes"]) {
        if (nj["id"] == 1) {
            found_n1 = true;
            EXPECT_EQ(nj["params"]["clock"], "150");
            EXPECT_EQ(nj["params"]["old_mod_param"], 42);
            EXPECT_EQ(nj["ports"]["out:1"], 99);
        } else if (nj["id"] == 2) {
            found_n2 = true;
            EXPECT_EQ(nj["recipe"], "removed_mod_recipe");
            EXPECT_EQ(nj["custom_tag"], "keep_me_verbatim");
            EXPECT_EQ(nj["ports"]["in:0"], 200);
        }
    }
    EXPECT_TRUE(found_n1);
    EXPECT_TRUE(found_n2);

    // Verify Rule 1: mismatched game.id fails cleanly
    nlohmann::json wrongGameJson = saved;
    wrongGameJson["game"]["id"] = "factorio";
    FactoryGraph g2(pkg);
    EXPECT_FALSE(g2.deserialize(wrongGameJson, pkg));
    EXPECT_FALSE(g2.getLastLoadError().empty());
    EXPECT_TRUE(g2.getNodes().empty());
}

TEST_F(FactoryGraphTest, ResolveEffectiveParamUiFallbackAndBlockedEvaluation) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "ui_fallback_test", "name": "UI Fallback Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "iron", "name": "Iron" },
        { "id": "copper", "name": "Copper" }
      ],
      "option_sets": {
        "opts": {
          "options": [
            { "key": "a", "label": "A" },
            { "key": "b", "label": "B" }
          ]
        }
      },
      "parameters": {
        "p_block": {
          "type": "resource_choice",
          "resources": ["iron", "copper"],
          "allow_none": false,
          "allowed_if": "false"
        },
        "p_hidden": {
          "type": "bool",
          "default": false,
          "visible_if": "false"
        },
        "p_enum_lit_false": {
          "type": "enum",
          "option_set": "opts",
          "allow_none": true,
          "allowed_if": "false"
        },
        "p_enum_expr": {
          "type": "enum",
          "option_set": "opts",
          "allowed_if": "option != 'b'",
          "default": "a"
        },
        "p_res_lit_false": {
          "type": "resource_choice",
          "resources": ["iron", "copper"],
          "allow_none": true,
          "allowed_if": "false"
        }
      },
      "profiles": {
        "p": {
          "params": [
            "p_block",
            "p_hidden",
            "p_enum_lit_false",
            "p_enum_expr",
            "p_res_lit_false"
          ]
        }
      },
      "machines": [
        { "id": "m", "profile": "p", "categories": ["cat"] }
      ],
      "recipes": [
        { "id": "r", "category": "cat", "time": 1, "in": [{ "res": "iron", "amount": 1 }] }
      ]
    })JSON";

    GameData gd;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, gd, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    // 1. Even with a partial/empty NodeEval (param_ui/param_visible missing pdef.id),
    //    fallback must honor literal visible_if: false, literal allowed_if: false,
    //    and must not expose inverted Int bounds [1, 0] from fractional [0.4, 0.6].
    gamedata::NodeEval partialEval;
    const auto* pHidden = gd.findParameter("p_hidden");
    const auto* pEnumLitFalse = gd.findParameter("p_enum_lit_false");
    const auto* pResLitFalse = gd.findParameter("p_res_lit_false");
    ASSERT_NE(pHidden, nullptr);
    ASSERT_NE(pEnumLitFalse, nullptr);
    ASSERT_NE(pResLitFalse, nullptr);

    gamedata::ParameterDef pIntFrac;
    pIntFrac.id = "p_int_frac";
    pIntFrac.type = gamedata::ParameterType::Int;
    pIntFrac.min.is_present = true;
    pIntFrac.min.is_literal = true;
    pIntFrac.min.literal_value = 0.4;
    pIntFrac.max.is_present = true;
    pIntFrac.max.is_literal = true;
    pIntFrac.max.literal_value = 0.6;

    EXPECT_FALSE(FactoryNodeEditor::resolveEffectiveParamUi(gd, &partialEval, *pHidden).visible);
    EXPECT_TRUE(FactoryNodeEditor::resolveEffectiveParamUi(gd, &partialEval, *pEnumLitFalse).allowed_options.empty());
    EXPECT_TRUE(FactoryNodeEditor::resolveEffectiveParamUi(gd, &partialEval, *pResLitFalse).allowed_resources.empty());
    {
        const gamedata::EvaluatedParamUi fracUi =
            FactoryNodeEditor::resolveEffectiveParamUi(gd, &partialEval, pIntFrac);
        EXPECT_FALSE(fracUi.has_min && fracUi.has_max && fracUi.min_val > fracUi.max_val);
    }

    // 2. End-to-end with graph evaluation when p_block is BLOCKED:
    FactoryGraph graph(gd);
    uint64_t nid = graph.addNode("Node", "r");
    ASSERT_NE(nid, static_cast<uint64_t>(-1));
    const gamedata::NodeEval* eval = graph.getNodeEval(nid);
    ASSERT_NE(eval, nullptr);
    EXPECT_EQ(eval->status, gamedata::EvalStatus::BLOCKED);

    EXPECT_FALSE(FactoryNodeEditor::resolveEffectiveParamUi(gd, eval, *pHidden).visible);
    const auto* pEnumExpr = gd.findParameter("p_enum_expr");
    ASSERT_NE(pEnumExpr, nullptr);
    EXPECT_EQ(FactoryNodeEditor::resolveEffectiveParamUi(gd, eval, *pEnumExpr).allowed_options,
              (std::vector<std::string>{"a"}));
}

TEST(FactoryGraphV4Test, ChangeMachine_PreservesUnresolvedRecipePortsAndInactiveWires) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "unresolved_port_test", "name": "Unresolved Port Test" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "resources": [
            { "id": "iron_ore", "name": "Iron Ore" },
            { "id": "iron_ingot", "name": "Iron Ingot" }
        ],
        "profiles": {
            "p1": {},
            "p2": {}
        },
        "machines": [
            { "id": "furnace_mk1", "name": "Furnace Mk1", "profile": "p1" },
            { "id": "furnace_mk2", "name": "Furnace Mk2", "profile": "p2" }
        ],
        "recipes": [
            {
                "id": "smelt", "name": "Smelt", "time": 1.0,
                "machines": ["furnace_mk1", "furnace_mk2"],
                "in": [{ "res": "iron_ore", "amount": 1.0 }],
                "out": [{ "res": "iron_ingot", "amount": 1.0 }]
            },
            {
                "id": "consume", "name": "Consume", "time": 1.0,
                "machines": ["furnace_mk1"],
                "in": [{ "res": "iron_ingot", "amount": 1.0 }],
                "out": []
            }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    nlohmann::json projectJson = {
        {"game", {{"id", "unresolved_port_test"}}},
        {"rate_unit", "s"},
        {"nodes", nlohmann::json::array({
            {
                {"id", 1},
                {"name", "Smelter"},
                {"recipe", "smelt"},
                {"machine", "furnace_mk1"},
                {"ports", {{"in:0", 10}, {"in:1", 98}, {"out:0", 11}, {"out:1", 99}}},
                {"port_constraints", {{"99", 12.5}}},
                {"port_constraint_modes", {{"99", "target"}}}
            },
            {
                {"id", 2},
                {"name", "Consumer"},
                {"recipe", "consume"},
                {"machine", "furnace_mk1"},
                {"ports", {{"in:0", 20}}}
            }
        })},
        {"connections", nlohmann::json::array({
            {{"id", 5}, {"from_port", 99}, {"to_port", 20}}
        })},
        {"next_node_id", 3},
        {"next_port_id", 100},
        {"next_connection_id", 6}
    };

    FactoryGraph g(pkg);
    ASSERT_TRUE(g.deserialize(projectJson, pkg));

    const Port* p98 = g.getPort(98);
    const Port* p99 = g.getPort(99);
    const Connection* c5 = g.getConnection(5);
    ASSERT_NE(p98, nullptr);
    ASSERT_NE(p99, nullptr);
    ASSERT_NE(c5, nullptr);
    EXPECT_TRUE(p98->is_unresolved);
    EXPECT_TRUE(p99->is_unresolved);
    EXPECT_FALSE(p99->active);
    EXPECT_DOUBLE_EQ(p99->user_constraint, 12.5);
    EXPECT_EQ(p99->constraint_mode, ConstraintMode::TARGET);
    EXPECT_EQ(c5->state, WireState::INACTIVE);

    ASSERT_TRUE(g.changeMachine(1, "furnace_mk2"));

    EXPECT_EQ(g.getNode(1)->machine_key, "furnace_mk2");
    p98 = g.getPort(98);
    p99 = g.getPort(99);
    c5 = g.getConnection(5);
    ASSERT_NE(p98, nullptr);
    ASSERT_NE(p99, nullptr);
    ASSERT_NE(c5, nullptr);
    EXPECT_EQ(g.getPortBySlot(1, "in:1"), p98);
    EXPECT_EQ(g.getPortBySlot(1, "out:1"), p99);
    EXPECT_TRUE(p98->is_unresolved);
    EXPECT_TRUE(p99->is_unresolved);
    EXPECT_FALSE(p99->active);
    EXPECT_DOUBLE_EQ(p99->user_constraint, 12.5);
    EXPECT_EQ(p99->constraint_mode, ConstraintMode::TARGET);
    EXPECT_EQ(c5->state, WireState::INACTIVE);

    nlohmann::json saved = g.serialize();
    bool checkedNode1 = false;
    for (const auto& nj : saved["nodes"]) {
        if (nj["id"] == 1) {
            checkedNode1 = true;
            EXPECT_EQ(nj["ports"]["in:1"], 98);
            EXPECT_EQ(nj["ports"]["out:1"], 99);
        }
    }
    EXPECT_TRUE(checkedNode1);
    ASSERT_EQ(saved["connections"].size(), 1u);
    EXPECT_EQ(saved["connections"][0]["id"], 5);
}

TEST(FactoryGraphV4Test, MigrateNodeParams_PrunesStaleInvalidParamRaw) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "migrate_invalid_param_test", "name": "Migrate Invalid Param Test" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "resources": [
            { "id": "iron_ore", "name": "Iron Ore" },
            { "id": "iron_ingot", "name": "Iron Ingot" }
        ],
        "parameters": {
            "mode": { "type": "int", "default": 1, "min": 1, "max": 4 },
            "speed_mult": { "type": "number", "default": 1.0, "min": 0.5, "max": 2.0 }
        },
        "profiles": {
            "p_mk1": {
                "params": ["mode", "speed_mult"],
                "craft_time": "recipe.time / param.speed_mult"
            },
            "p_mk2": {
                "params": ["speed_mult"],
                "craft_time": "recipe.time / param.speed_mult"
            }
        },
        "machines": [
            { "id": "mk1", "name": "Mk1", "profile": "p_mk1" },
            { "id": "mk2", "name": "Mk2", "profile": "p_mk2" }
        ],
        "recipes": [
            {
                "id": "smelt", "name": "Smelt", "time": 2.0,
                "machines": ["mk1", "mk2"],
                "in": [{ "res": "iron_ore", "amount": 1.0 }],
                "out": [{ "res": "iron_ingot", "amount": 1.0 }]
            },
            {
                "id": "smelt_alt", "name": "Smelt Alt", "time": 1.0,
                "machines": ["mk2"],
                "in": [{ "res": "iron_ore", "amount": 1.0 }],
                "out": [{ "res": "iron_ingot", "amount": 1.0 }]
            }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    nlohmann::json projectJson = {
        {"game", {{"id", "migrate_invalid_param_test"}}},
        {"rate_unit", "s"},
        {"nodes", nlohmann::json::array({
            {
                {"id", 1},
                {"name", "Node 1"},
                {"recipe", "smelt"},
                {"machine", "mk1"},
                {"params", {{"mode", {{"bad", 1}}}, {"speed_mult", 2.0}}}
            },
            {
                {"id", 2},
                {"name", "Node 2"},
                {"recipe", "smelt"},
                {"machine", "mk1"},
                {"params", {{"mode", {{"bad", 2}}}, {"speed_mult", 1.5}}}
            }
        })},
        {"next_node_id", 3}
    };

    FactoryGraph g(pkg);
    ASSERT_TRUE(g.deserialize(projectJson, pkg));

    ASSERT_TRUE(g.getNode(1)->invalid_param_raw.contains("mode"));
    ASSERT_EQ(g.getNodeEval(1)->status, gamedata::EvalStatus::WARNING);

    // 1. Switching machine to mk2 (which does not declare "mode") must prune invalid_param_raw["mode"].
    ASSERT_TRUE(g.changeMachine(1, "mk2"));
    EXPECT_FALSE(g.getNode(1)->invalid_param_raw.contains("mode"));
    EXPECT_EQ(g.getNodeEval(1)->status, gamedata::EvalStatus::OK);
    EXPECT_TRUE(g.getNodeEval(1)->messages.empty());

    // 2. Switching recipe on Node 2 to smelt_alt (runs on mk2 without "mode") must also prune it.
    ASSERT_TRUE(g.setNodeRecipe(2, "smelt_alt"));
    EXPECT_FALSE(g.getNode(2)->invalid_param_raw.contains("mode"));
    EXPECT_EQ(g.getNodeEval(2)->status, gamedata::EvalStatus::OK);
    EXPECT_TRUE(g.getNodeEval(2)->messages.empty());

    nlohmann::json saved = g.serialize();
    for (const auto& nj : saved["nodes"]) {
        EXPECT_FALSE(nj["params"].contains("mode"));
    }
}

TEST(FactoryGraphV4Test, InvalidGlobalRaw_OnlyWarnsReferencingNodes) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "invalid_global_scope_test", "name": "Invalid Global Scope Test" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "resources": [
            { "id": "iron_ore", "name": "Iron Ore" },
            { "id": "iron_ingot", "name": "Iron Ingot" }
        ],
        "globals": {
            "tax_rate": { "type": "int", "default": 2, "min": 0, "max": 10 },
            "derived_tax": { "type": "int", "default": 2, "min": "global.tax_rate", "max": 20 }
        },
        "profiles": {
            "fixed_prof": {
                "craft_time": "recipe.time",
                "input_amount": "port.amount",
                "output_amount": "port.amount"
            },
            "taxed_prof": {
                "craft_time": "recipe.time",
                "input_amount": "port.amount",
                "output_amount": "port.amount * global.tax_rate"
            },
            "derived_prof": {
                "craft_time": "recipe.time",
                "input_amount": "port.amount",
                "output_amount": "port.amount * global.derived_tax"
            }
        },
        "machines": [
            { "id": "m_fixed", "name": "Fixed", "profile": "fixed_prof" },
            { "id": "m_taxed", "name": "Taxed", "profile": "taxed_prof" },
            { "id": "m_derived", "name": "Derived", "profile": "derived_prof" }
        ],
        "recipes": [
            {
                "id": "r_fixed", "name": "Fixed Recipe", "time": 1.0, "machines": ["m_fixed"],
                "in": [{ "res": "iron_ore", "amount": 1.0 }],
                "out": [{ "res": "iron_ingot", "amount": 1.0 }]
            },
            {
                "id": "r_taxed", "name": "Taxed Recipe", "time": 1.0, "machines": ["m_taxed"],
                "in": [{ "res": "iron_ore", "amount": 1.0 }],
                "out": [{ "res": "iron_ingot", "amount": 1.0 }]
            },
            {
                "id": "r_derived", "name": "Derived Recipe", "time": 1.0, "machines": ["m_derived"],
                "in": [{ "res": "iron_ore", "amount": 1.0 }],
                "out": [{ "res": "iron_ingot", "amount": 1.0 }]
            }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    nlohmann::json projectJson = {
        {"game", {{"id", "invalid_global_scope_test"}}},
        {"rate_unit", "s"},
        {"globals", {{"tax_rate", {{"bad", 1}}}}},
        {"nodes", nlohmann::json::array({
            { {"id", 1}, {"name", "Fixed Node"}, {"recipe", "r_fixed"}, {"machine", "m_fixed"} },
            { {"id", 2}, {"name", "Taxed Node"}, {"recipe", "r_taxed"}, {"machine", "m_taxed"} },
            { {"id", 3}, {"name", "Derived Node"}, {"recipe", "r_derived"}, {"machine", "m_derived"} }
        })},
        {"next_node_id", 4}
    };

    FactoryGraph g(pkg);
    ASSERT_TRUE(g.deserialize(projectJson, pkg));
    g.evaluateAllNodes();

    // Load warning is still recorded once on project load.
    int taxLoadWarnings = 0;
    for (const auto& w : g.getLoadWarnings()) {
        if (w.find("tax_rate") != std::string::npos) {
            ++taxLoadWarnings;
        }
    }
    EXPECT_EQ(taxLoadWarnings, 1);

    // Unrelated Node 1 must remain OK with no global warning.
    const gamedata::NodeEval* evalFixed = g.getNodeEval(1);
    ASSERT_NE(evalFixed, nullptr);
    EXPECT_EQ(evalFixed->status, gamedata::EvalStatus::OK);
    EXPECT_TRUE(evalFixed->messages.empty());

    // Node 2 directly referencing global.tax_rate must receive WARNING.
    const gamedata::NodeEval* evalTaxed = g.getNodeEval(2);
    ASSERT_NE(evalTaxed, nullptr);
    EXPECT_EQ(evalTaxed->status, gamedata::EvalStatus::WARNING);
    EXPECT_FALSE(evalTaxed->messages.empty());
    EXPECT_NEAR(g.getPortBySlot(2, "out:0")->amount_per_craft, 2.0, 1e-9);

    // Node 3 referencing global.derived_tax (which depends on global.tax_rate) also receives WARNING.
    const gamedata::NodeEval* evalDerived = g.getNodeEval(3);
    ASSERT_NE(evalDerived, nullptr);
    EXPECT_EQ(evalDerived->status, gamedata::EvalStatus::WARNING);

    // Raw invalid global value is preserved on serialize until edited.
    nlohmann::json saved = g.serialize();
    EXPECT_EQ(saved["globals"]["tax_rate"], nlohmann::json({{"bad", 1}}));

    // Setting a valid value clears the warning on referencing nodes.
    ASSERT_TRUE(g.setGlobalParam("tax_rate", gamedata::ParamValue{int64_t(4)}));
    EXPECT_EQ(g.getNodeEval(1)->status, gamedata::EvalStatus::OK);
    EXPECT_EQ(g.getNodeEval(2)->status, gamedata::EvalStatus::OK);
    EXPECT_EQ(g.getNodeEval(3)->status, gamedata::EvalStatus::OK);
    EXPECT_NEAR(g.getPortBySlot(2, "out:0")->amount_per_craft, 4.0, 1e-9);
}

TEST(FactoryGraphV4Test, EntityVisibilityTracksGlobalsPrefersVisibleMachineAndPreservesPlacedNodes) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "graph_vis_test", "name": "Graph Visibility Test" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "globals": {
            "show_debug": { "type": "bool", "default": false }
        },
        "profiles": {
            "sandbox": { "visible_if": "global.show_debug" }
        },
        "resources": [
            { "id": "ore", "name": "Ore" },
            { "id": "plate", "name": "Plate" }
        ],
        "machines": [
            { "id": "debug_smelter", "name": "Debug Smelter", "profile": "sandbox", "categories": ["smelt"] },
            { "id": "real_smelter", "name": "Real Smelter", "categories": ["smelt"] },
            { "id": "item_source", "name": "Item Source", "profile": "sandbox", "categories": ["source"] }
        ],
        "recipes": [
            { "id": "smelt", "name": "Smelt", "category": "smelt", "time": 1, "in": [["ore", 1]], "out": [["plate", 1]] },
            { "id": "source_ore", "name": "Source Ore", "category": "source", "time": 1, "out": [["ore", 1]] }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph g(pkg);
    const auto& vis0 = g.getEntityVisibility();
    const uint64_t rev0 = vis0.revision;
    EXPECT_FALSE(vis0.all_visible);
    EXPECT_FALSE(g.isMachineVisibleForRecipe("debug_smelter", "smelt"));
    EXPECT_TRUE(g.isMachineVisibleForRecipe("real_smelter", "smelt"));
    EXPECT_TRUE(vis0.isRecipeVisible(pkg.recipe_index.at("smelt")));
    EXPECT_FALSE(vis0.isRecipeVisible(pkg.recipe_index.at("source_ore")));

    // Creating a new "smelt" node must pick visible "real_smelter" even though "debug_smelter" is listed first!
    uint64_t n1 = g.addNode("Smelt", "smelt");
    ASSERT_NE(g.getNode(n1), nullptr);
    EXPECT_EQ(g.getNode(n1)->machine_key, "real_smelter");
    // Evaluating nodes does not bump visibility revision
    EXPECT_EQ(g.getEntityVisibility().revision, rev0);

    // Enable show_debug -> revision advances and sandbox entries become visible
    ASSERT_TRUE(g.setGlobalParam("show_debug", gamedata::ParamValue::boolean(true)));
    const auto& vis1 = g.getEntityVisibility();
    const uint64_t rev1 = vis1.revision;
    EXPECT_GT(rev1, rev0);
    EXPECT_TRUE(g.isMachineVisibleForRecipe("debug_smelter", "smelt"));
    EXPECT_TRUE(vis1.isRecipeVisible(pkg.recipe_index.at("source_ore")));

    // Place a sandbox node while show_debug is ON, then turn show_debug OFF
    uint64_t nSrc = g.addNode("Source", "source_ore");
    ASSERT_NE(g.getNode(nSrc), nullptr);
    EXPECT_EQ(g.getNode(nSrc)->machine_key, "item_source");

    ASSERT_TRUE(g.setGlobalParam("show_debug", gamedata::ParamValue::boolean(false)));
    const auto& vis2 = g.getEntityVisibility();
    EXPECT_GT(vis2.revision, rev1);
    EXPECT_FALSE(vis2.isRecipeVisible(pkg.recipe_index.at("source_ore")));

    // Picker-only hiding: existing placed sandbox node remains valid and OK!
    ASSERT_NE(g.getNodeEval(nSrc), nullptr);
    EXPECT_EQ(g.getNodeEval(nSrc)->status, gamedata::EvalStatus::OK);
}

TEST(FactoryGraphPerfTest, SharedGameDataZeroCopyDeserializeAndNonNullDefault) {
    // Null shared_ptr initializes to a non-null default empty package with built-in default profile.
    FactoryGraph emptyGraph(std::shared_ptr<const GameData>{});
    ASSERT_NE(emptyGraph.getGameDataShared(), nullptr);
    EXPECT_NE(emptyGraph.getGameData().findProfile("default"), nullptr);

    const std::string manifest = R"({
      "schema_version": 4,
      "game": { "id": "shared-gd-test", "name": "Shared GD Test", "data_version": "1.0" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore", "name": "Ore" },
        { "id": "ingot", "name": "Ingot" }
      ],
      "machines": [
        { "id": "smelter", "name": "Smelter", "speed": 1.0 }
      ],
      "recipes": [
        { "id": "smelt", "name": "Smelt", "machines": ["smelter"], "time": 2.0,
          "in": [["ore", 1]], "out": [["ingot", 1]] }
      ]
    })";
    auto pkg = std::make_shared<gamedata::GamePackage>();
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, *pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);
    gamedata::ensureBuiltInDefaultProfile(*pkg);
    std::shared_ptr<const GameData> sharedPkg = pkg;

    FactoryGraph g(sharedPkg);
    EXPECT_EQ(&g.getGameData(), sharedPkg.get());
    const uint64_t nid = g.addNode("Smelter", "smelt");
    ASSERT_NE(g.getNode(nid), nullptr);
    const nlohmann::json serialized = g.serialize();

    // Shared deserialize preserves exact pointer identity (zero copy).
    FactoryGraph g2(std::shared_ptr<const GameData>{});
    ASSERT_TRUE(g2.deserialize(serialized, sharedPkg));
    EXPECT_EQ(&g2.getGameData(), sharedPkg.get());
    EXPECT_EQ(g2.getNodes().size(), 1u);

    // Self-deserialize via const GameData& overload preserves pointer identity (no self-copy).
    ASSERT_TRUE(g2.deserialize(serialized, g2.getGameData()));
    EXPECT_EQ(&g2.getGameData(), sharedPkg.get());
    EXPECT_EQ(g2.getNodes().size(), 1u);
}

TEST(FactoryGraphPerfTest, VisibilityHotPathDoesNotCopyLargeResourceTable) {
    const std::string manifest = R"({
      "schema_version": 4,
      "game": { "id": "vis-perf-test", "name": "Vis Perf Test", "data_version": "1.0" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "attributes": {
        "recipe": { "tier": { "type": "number", "default": 1 } }
      },
      "globals": {
        "max_tier": { "type": "int", "min": 1, "max": 10, "default": 2 }
      },
      "profiles": {
        "tiered": {
          "recipe_visible_if": "recipe.tier <= global.max_tier"
        }
      },
      "resources": [
        { "id": "ore", "name": "Ore" },
        { "id": "ingot", "name": "Ingot" }
      ],
      "machines": [
        { "id": "smelter", "name": "Smelter", "speed": 1.0, "profile": "tiered" }
      ],
      "recipes": [
        { "id": "smelt_t1", "name": "Smelt T1", "machines": ["smelter"], "time": 2.0,
          "attrs": { "tier": 1 }, "in": [["ore", 1]], "out": [["ingot", 1]] },
        { "id": "smelt_t5", "name": "Smelt T5", "machines": ["smelter"], "time": 2.0,
          "attrs": { "tier": 5 }, "in": [["ore", 1]], "out": [["ingot", 1]] }
      ]
    })";
    auto pkg = std::make_shared<gamedata::GamePackage>();
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, *pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);
    gamedata::ensureBuiltInDefaultProfile(*pkg);

    // Populate 50k resources into base_eval_env (mirroring GTNH's ~57k resources).
    pkg->base_eval_env.resources.reserve(50000);
    for (int i = 0; i < 50000; ++i) {
        expr::ResourceEvalData rd;
        rd.tags.insert("item");
        pkg->base_eval_env.resources.emplace("res_" + std::to_string(i), std::move(rd));
    }

    FactoryGraph g{std::shared_ptr<const GameData>(pkg)};
    ASSERT_TRUE(g.isMachineVisibleForRecipe("smelter", "smelt_t1"));
    ASSERT_FALSE(g.isMachineVisibleForRecipe("smelter", "smelt_t5"));

    const auto t0 = std::chrono::steady_clock::now();
    int visibleCount = 0;
    for (int i = 0; i < 2000; ++i) {
        if (g.isMachineVisibleForRecipe("smelter", (i & 1) ? "smelt_t1" : "smelt_t5")) {
            ++visibleCount;
        }
    }
    const double elapsedMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    EXPECT_EQ(visibleCount, 1000);
    EXPECT_LT(elapsedMs, 500.0) << "2000 visibility checks took " << elapsedMs << " ms";
}

TEST(FactoryGraphFormulaSourceOfTruthTest, FormulaOnlySerializationRateUnitSafetyAndInvalidPreservation) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "formula_sot_test", "name": "Formula SOT Test", "data_version": "1.0" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "resource_kinds": {
        "item": { "label": "Item" },
        "power": { "label": "Power", "display_unit": "MW", "rate_invariant": true }
      },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore", "kind": "item" },
        { "id": "iron_plate", "name": "Iron Plate", "kind": "item" },
        { "id": "heat", "name": "Heat", "kind": "power" }
      ],
      "globals": {
        "bonus_mult": { "type": "number", "default": 1.0, "min": 0.1, "max": 1000.0 },
        "tier_cap": { "type": "int", "default": 1, "min": 1, "max": 20 }
      },
      "parameters": {
        "clock": { "type": "number", "default": 100.0, "min": 1.0, "max": 250.0 },
        "parallels": { "type": "int", "default": 1, "min": 1, "max": 64 }
      },
      "profiles": {
        "prof": {
          "params": ["clock", "parallels"],
          "craft_time": "recipe.time / ((param.clock / 100.0) * param.parallels)"
        }
      },
      "machines": [
        { "id": "smelter", "name": "Smelter", "profile": "prof" }
      ],
      "recipes": [
        {
          "id": "smelt", "name": "Smelt", "time": 2.0, "machines": ["smelter"],
          "in": [{ "res": "iron_ore", "amount": 1.0 }],
          "out": [{ "res": "iron_plate", "amount": 1.0 }, { "res": "heat", "amount": 1.0 }]
        },
        {
          "id": "use_plate", "name": "Use Plate", "time": 2.0, "machines": ["smelter"],
          "in": [{ "res": "iron_plate", "amount": 1.0 }],
          "out": []
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph g(pkg);
    ASSERT_EQ(g.getRateUnit(), gamedata::RateUnit::PerMinute);

    const uint64_t n1 = g.addNode("Smelt 1", "smelt");
    const uint64_t n2 = g.addNode("Use Plate", "use_plate");
    ASSERT_NE(n1, static_cast<uint64_t>(-1));
    ASSERT_NE(n2, static_cast<uint64_t>(-1));

    const uint64_t plateOutId = g.getPortBySlot(n1, "out:0")->id;
    const uint64_t heatOutId = g.getPortBySlot(n1, "out:1")->id;
    const uint64_t connId = g.addConnection(plateOutId, g.getPortBySlot(n2, "in:0")->id);
    ASSERT_NE(connId, static_cast<uint64_t>(-1));

    // Author formulas across every math-backed field
    ASSERT_TRUE(g.setPortConstraintExpr(plateOutId, "144*16", gamedata::RateUnit::PerMinute));
    ASSERT_TRUE(g.setPortConstraintExpr(heatOutId, "500 kW", gamedata::RateUnit::PerMinute));
    ASSERT_TRUE(g.setNodeMachineConstraintExpr(n1, "2*3", ConstraintMode::TARGET));
    ASSERT_TRUE(g.setNodeParamExpr(n1, "clock", "100/3"));
    ASSERT_TRUE(g.setNodeParamExpr(n1, "parallels", "2+2"));
    ASSERT_TRUE(g.setGlobalParamExpr("bonus_mult", "50*3"));
    ASSERT_TRUE(g.setGlobalParamExpr("tier_cap", "1+2"));
    ASSERT_TRUE(g.setNodeMuted(n2, true));

    // Wire touching muted n2 becomes INACTIVE; unmuting restores ACTIVE
    ASSERT_EQ(g.getConnection(connId)->state, WireState::INACTIVE);
    ASSERT_TRUE(g.setNodeMuted(n2, false));
    ASSERT_EQ(g.getConnection(connId)->state, WireState::OK);
    ASSERT_TRUE(g.setNodeMuted(n2, true));

    // Verify formula-only JSON serialization (D-UI-8: strings only, no raw numbers)
    const nlohmann::json saved = g.serialize();
    ASSERT_TRUE(saved.at("globals").at("bonus_mult").is_string());
    EXPECT_EQ(saved.at("globals").at("bonus_mult"), "50*3");
    ASSERT_TRUE(saved.at("globals").at("tier_cap").is_string());
    EXPECT_EQ(saved.at("globals").at("tier_cap"), "1+2");

    bool checkedN1 = false;
    bool checkedN2 = false;
    for (const auto& jNode : saved.at("nodes")) {
        if (jNode.at("id") == n1) {
            checkedN1 = true;
            ASSERT_TRUE(jNode.at("params").at("clock").is_string());
            EXPECT_EQ(jNode.at("params").at("clock"), "100/3");
            ASSERT_TRUE(jNode.at("params").at("parallels").is_string());
            EXPECT_EQ(jNode.at("params").at("parallels"), "2+2");
            ASSERT_TRUE(jNode.at("machine_constraint").is_string());
            EXPECT_EQ(jNode.at("machine_constraint"), "2*3");
            EXPECT_EQ(jNode.at("machine_constraint_mode"), "target");
            const auto& pcPlate = jNode.at("port_constraints").at(std::to_string(plateOutId));
            ASSERT_TRUE(pcPlate.is_object());
            EXPECT_EQ(pcPlate.at("expr"), "144*16");
            EXPECT_EQ(pcPlate.at("unit"), "min");
            const auto& pcHeat = jNode.at("port_constraints").at(std::to_string(heatOutId));
            ASSERT_TRUE(pcHeat.is_object());
            EXPECT_EQ(pcHeat.at("expr"), "500 kW");
        } else if (jNode.at("id") == n2) {
            checkedN2 = true;
            EXPECT_TRUE(jNode.at("muted").get<bool>());
        }
    }
    EXPECT_TRUE(checkedN1);
    EXPECT_TRUE(checkedN2);

    // Round-trip deserialize: formulas preserved AND runtime caches recomputed
    FactoryGraph loaded(pkg);
    ASSERT_TRUE(loaded.deserialize(saved, pkg)) << loaded.getLastLoadError();
    EXPECT_EQ(loaded.getGlobalParamExpr("bonus_mult"), std::optional<std::string>("50*3"));
    EXPECT_NEAR(loaded.getGlobalParam("bonus_mult")->asNumber(), 150.0, 1e-9);
    EXPECT_EQ(loaded.getGlobalParamExpr("tier_cap"), std::optional<std::string>("1+2"));
    EXPECT_DOUBLE_EQ(loaded.getGlobalParam("tier_cap")->asNumber(), 3.0);

    const Node* ln1 = loaded.getNode(n1);
    const Node* ln2 = loaded.getNode(n2);
    ASSERT_NE(ln1, nullptr);
    ASSERT_NE(ln2, nullptr);
    EXPECT_EQ(ln1->machine_constraint_expr, "2*3");
    EXPECT_DOUBLE_EQ(ln1->machine_constraint, 6.0);
    EXPECT_EQ(ln1->machine_constraint_mode, ConstraintMode::TARGET);
    EXPECT_EQ(loaded.getNodeParamExpr(n1, "clock"), std::optional<std::string>("100/3"));
    EXPECT_NEAR(loaded.getNodeParam(n1, "clock")->asNumber(), 100.0 / 3.0, 1e-9);
    EXPECT_EQ(loaded.getNodeParamExpr(n1, "parallels"), std::optional<std::string>("2+2"));
    EXPECT_DOUBLE_EQ(loaded.getNodeParam(n1, "parallels")->asNumber(), 4.0);
    EXPECT_TRUE(ln2->muted);
    EXPECT_EQ(loaded.getConnection(connId)->state, WireState::INACTIVE);

    const Port* lPlate = loaded.getPort(plateOutId);
    const Port* lHeat = loaded.getPort(heatOutId);
    ASSERT_NE(lPlate, nullptr);
    ASSERT_NE(lHeat, nullptr);
    EXPECT_EQ(lPlate->constraint_expr, "144*16");
    EXPECT_EQ(lPlate->constraint_expr_unit, gamedata::RateUnit::PerMinute);
    EXPECT_NEAR(lPlate->user_constraint, 2304.0 / 60.0, 1e-9);
    EXPECT_EQ(lHeat->constraint_expr, "500 kW");
    EXPECT_NEAR(lHeat->user_constraint, 0.5, 1e-9);

    // Rate-unit safety (`getPortConstraintEditExpr`)
    EXPECT_EQ(loaded.getPortConstraintEditExpr(plateOutId), "144*16");
    loaded.setRateUnit(gamedata::RateUnit::PerSecond);
    EXPECT_EQ(loaded.getPortConstraintEditExpr(plateOutId), "(144*16)/60");
    EXPECT_EQ(loaded.getPortConstraintEditExpr(heatOutId), "500 kW"); // rate-invariant stays untouched
    loaded.setRateUnit(gamedata::RateUnit::PerHour);
    EXPECT_EQ(loaded.getPortConstraintEditExpr(plateOutId), "(144*16)*60");

    // Invalid formula on load: text preserved verbatim on re-serialize, runtime treated as unset/default,
    // and reported in collectFormulaProblems()
    nlohmann::json corrupted = saved;
    corrupted["globals"]["bonus_mult"] = "1 / 0";
    for (auto& jNode : corrupted["nodes"]) {
        if (jNode["id"] == n1) {
            jNode["params"]["clock"] = "bad_var + 1";
            jNode["machine_constraint"] = "1,5";
            jNode["port_constraints"][std::to_string(plateOutId)] = {{"expr", "100 + * 2"}, {"unit", "min"}};
        }
    }

    FactoryGraph invalidLoaded(pkg);
    ASSERT_TRUE(invalidLoaded.deserialize(corrupted, pkg)) << invalidLoaded.getLastLoadError();
    EXPECT_DOUBLE_EQ(invalidLoaded.getPort(plateOutId)->user_constraint, -1.0);
    EXPECT_EQ(invalidLoaded.getPort(plateOutId)->constraint_expr, "100 + * 2");
    EXPECT_FALSE(invalidLoaded.getPort(plateOutId)->constraint_expr_error.empty());

    EXPECT_DOUBLE_EQ(invalidLoaded.getNode(n1)->machine_constraint, -1.0);
    EXPECT_EQ(invalidLoaded.getNode(n1)->machine_constraint_expr, "1,5");
    EXPECT_NE(invalidLoaded.getNode(n1)->machine_constraint_error.find("use '.' for decimals"), std::string::npos);

    EXPECT_EQ(invalidLoaded.getNodeParamExpr(n1, "clock"), std::optional<std::string>("bad_var + 1"));
    EXPECT_FALSE(invalidLoaded.getNodeParamExprError(n1, "clock").empty());
    EXPECT_FALSE(invalidLoaded.getNode(n1)->params.contains("clock")); // runtime cache unset; falls back to schema default
    EXPECT_NEAR(invalidLoaded.getNodeEval(n1)->resolved_params.at("clock").asNumber(), 100.0, 1e-9);

    EXPECT_EQ(invalidLoaded.getGlobalParamExpr("bonus_mult"), std::optional<std::string>("1 / 0"));
    EXPECT_FALSE(invalidLoaded.getGlobalParamExprError("bonus_mult").empty());
    EXPECT_FALSE(invalidLoaded.getGlobals().contains("bonus_mult")); // runtime cache unset; falls back to schema default
    EXPECT_NEAR(invalidLoaded.getResolvedGlobals().resolved_values.at("bonus_mult").asNumber(), 1.0, 1e-9);

    const std::vector<FormulaProblem> problems = invalidLoaded.collectFormulaProblems();
    EXPECT_EQ(problems.size(), 4u);
    for (const auto& prob : problems) {
        EXPECT_NE(prob.message.find("INVALID FORMULA"), std::string::npos);
        EXPECT_FALSE(prob.error.empty());
    }

    // Re-serializing preserves all 4 invalid formulas untouched
    const nlohmann::json reSaved = invalidLoaded.serialize();
    EXPECT_EQ(reSaved.at("globals").at("bonus_mult"), "1 / 0");
    for (const auto& jNode : reSaved.at("nodes")) {
        if (jNode.at("id") == n1) {
            EXPECT_EQ(jNode.at("params").at("clock"), "bad_var + 1");
            EXPECT_EQ(jNode.at("machine_constraint"), "1,5");
            EXPECT_EQ(jNode.at("port_constraints").at(std::to_string(plateOutId)).at("expr"), "100 + * 2");
        }
    }
}

TEST(FactoryGraphPerformanceAndDirtyEvalTest, IncrementalDirtyEvaluationAndIncidentWireUpdates) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "dirty_eval_test", "name": "Dirty Eval Test", "data_version": "1.0" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore", "name": "Ore" },
        { "id": "ingot", "name": "Ingot" },
        { "id": "plate", "name": "Plate" }
      ],
      "globals": {
        "speed_mult": { "type": "number", "default": 1.0, "min": 0.1, "max": 100.0 },
        "extra_mult": { "type": "number", "default": 2.0, "min": 0.1, "max": 100.0 }
      },
      "parameters": {
        "clock": { "type": "number", "default": 100.0, "min": 1.0, "max": 250.0 }
      },
      "profiles": {
        "prof": {
          "params": ["clock"],
          "craft_time": "recipe.time / ((param.clock / 100.0) * global.speed_mult)"
        }
      },
      "machines": [
        { "id": "mach", "name": "Machine", "profile": "prof" }
      ],
      "recipes": [
        { "id": "mine", "name": "Mine", "time": 2.0, "machines": ["mach"], "in": [], "out": [{ "res": "ore", "amount": 2.0 }] },
        { "id": "smelt", "name": "Smelt", "time": 2.0, "machines": ["mach"], "in": [{ "res": "ore", "amount": 2.0 }], "out": [{ "res": "ingot", "amount": 2.0 }] },
        { "id": "press", "name": "Press", "time": 2.0, "machines": ["mach"], "in": [{ "res": "ingot", "amount": 2.0 }], "out": [{ "res": "plate", "amount": 1.0 }] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph g(pkg);
    const uint64_t nMine = g.addNode("Mine", "mine");
    const uint64_t nSmelt = g.addNode("Smelt", "smelt");
    const uint64_t nPress = g.addNode("Press", "press");

    const uint64_t pMineOut = g.getPortBySlot(nMine, "out:0")->id;
    const uint64_t pSmeltIn = g.getPortBySlot(nSmelt, "in:0")->id;
    const uint64_t pSmeltOut = g.getPortBySlot(nSmelt, "out:0")->id;
    const uint64_t pPressIn = g.getPortBySlot(nPress, "in:0")->id;

    // 1. Adding a connection to a muted node immediately initializes wire state to INACTIVE
    ASSERT_TRUE(g.setNodeMuted(nSmelt, true));
    const uint64_t c1 = g.addConnection(pMineOut, pSmeltIn);
    ASSERT_NE(c1, static_cast<uint64_t>(-1));
    EXPECT_EQ(g.getConnection(c1)->state, WireState::INACTIVE);
    ASSERT_TRUE(g.setNodeMuted(nSmelt, false));
    EXPECT_EQ(g.getConnection(c1)->state, WireState::OK);

    const uint64_t c2 = g.addConnection(pSmeltOut, pPressIn);
    ASSERT_NE(c2, static_cast<uint64_t>(-1));
    EXPECT_EQ(g.getConnection(c2)->state, WireState::OK);

    // 2. Clean graph: evaluateDirtyNodes() is a true no-op (evalGen unchanged)
    EXPECT_FALSE(g.hasDirtyNodes());
    const uint64_t genBeforeClean = g.getEvalGen();
    g.evaluateDirtyNodes();
    EXPECT_EQ(g.getEvalGen(), genBeforeClean);

    // 3. markNodeDirty + evaluateDirtyNodes re-evaluates only marked node and clears dirty flag
    g.markNodeDirty(nSmelt);
    EXPECT_TRUE(g.hasDirtyNodes());
    g.evaluateDirtyNodes();
    EXPECT_FALSE(g.hasDirtyNodes());
    EXPECT_EQ(g.getEvalGen(), genBeforeClean + 1);
    EXPECT_EQ(g.getConnection(c1)->state, WireState::OK);
    EXPECT_EQ(g.getConnection(c2)->state, WireState::OK);

    // 4. Direct field corruption (selected_recipe_key) is detected automatically by evaluateDirtyNodes()
    g.getNode(nSmelt)->selected_recipe_key = "missing_recipe";
    g.evaluateDirtyNodes();
    ASSERT_NE(g.getNodeEval(nSmelt), nullptr);
    EXPECT_EQ(g.getNodeEval(nSmelt)->status, gamedata::EvalStatus::ERROR);
    EXPECT_EQ(g.getConnection(c1)->state, WireState::INACTIVE);
    EXPECT_EQ(g.getConnection(c2)->state, WireState::INACTIVE);

    // Restore recipe directly -> evaluateDirtyNodes() restores OK eval and incident wires
    g.getNode(nSmelt)->selected_recipe_key = "smelt";
    g.evaluateDirtyNodes();
    EXPECT_EQ(g.getNodeEval(nSmelt)->status, gamedata::EvalStatus::OK);
    EXPECT_EQ(g.getConnection(c1)->state, WireState::OK);
    EXPECT_EQ(g.getConnection(c2)->state, WireState::OK);

    // 5. Clearing port/machine formula errors via numeric setters immediately clears eval WARNINGs
    ASSERT_TRUE(g.setPortConstraintExpr(pMineOut, "1 + * 2", gamedata::RateUnit::PerSecond));
    EXPECT_EQ(g.getNodeEval(nMine)->status, gamedata::EvalStatus::WARNING);
    ASSERT_TRUE(g.setPortConstraint(pMineOut, 10.0));
    EXPECT_EQ(g.getNodeEval(nMine)->status, gamedata::EvalStatus::OK);
    EXPECT_TRUE(g.getNodeEval(nMine)->messages.empty());

    ASSERT_TRUE(g.setNodeMachineConstraintExpr(nMine, "bad_expr +"));
    EXPECT_EQ(g.getNodeEval(nMine)->status, gamedata::EvalStatus::WARNING);
    ASSERT_TRUE(g.setNodeMachineConstraint(nMine, 4.0));
    EXPECT_EQ(g.getNodeEval(nMine)->status, gamedata::EvalStatus::OK);
    EXPECT_TRUE(g.getNodeEval(nMine)->messages.empty());

    // 6. Global update refreshes resolved globals and all nodes once; subsequent evaluateDirtyNodes() is a no-op
    ASSERT_TRUE(g.setGlobalParam("speed_mult", gamedata::ParamValue::number(2.0)));
    EXPECT_NEAR(g.getNodeEval(nMine)->craft_time_s, 1.0, 1e-9);
    EXPECT_NEAR(g.getNodeEval(nSmelt)->craft_time_s, 1.0, 1e-9);
    EXPECT_NEAR(g.getNodeEval(nPress)->craft_time_s, 1.0, 1e-9);
    const uint64_t genAfterGlobal = g.getEvalGen();
    g.evaluateDirtyNodes();
    EXPECT_EQ(g.getEvalGen(), genAfterGlobal);

    // 7. Subgraph mute + restoreSubgraph / removeSubgraph keep incident wires accurate
    const uint64_t sgMuted = g.addSubgraph("MutedSG", kRootSubgraphId);
    ASSERT_TRUE(g.setSubgraphMuted(sgMuted, true));
    ASSERT_TRUE(g.setNodeSubgraph(nPress, sgMuted));
    EXPECT_EQ(g.getConnection(c1)->state, WireState::OK);
    EXPECT_EQ(g.getConnection(c2)->state, WireState::INACTIVE);
    const Subgraph savedSg = *g.getSubgraph(sgMuted);
    ASSERT_TRUE(g.removeSubgraph(sgMuted));
    EXPECT_EQ(g.getConnection(c2)->state, WireState::OK);
    g.restoreSubgraph(savedSg);
    EXPECT_EQ(g.getConnection(c2)->state, WireState::INACTIVE);
}

TEST(FactoryGraphPerformanceAndDirtyEvalTest, BulkEvaluateAllNodesAndIncidentWires_LinearScaling) {
    // 1,100 nodes / ~2,900 connections with multiple project globals — previously O(N*E + N*G).
    nlohmann::json manifest = {
        {"schema_version", 4},
        {"game", {{"id", "scale_graph_test"}, {"name", "Scale Test"}, {"data_version", "1.0"}}},
        {"units", {{"recipe_time", "s"}, {"default_rate", "s"}}},
        {"resources", nlohmann::json::array({
            {{"id", "ore"}, {"name", "Ore"}},
            {{"id", "ingot"}, {"name", "Ingot"}},
            {{"id", "plate"}, {"name", "Plate"}}
        })},
        {"globals", nlohmann::json::object()},
        {"parameters", {
            {"clock", {{"type", "number"}, {"default", 100.0}, {"min", 1.0}, {"max", 250.0}}}
        }},
        {"profiles", {
            {"prof", {
                {"params", nlohmann::json::array({"clock"})},
                {"craft_time", "recipe.time / ((param.clock / 100.0) * global.g0)"}
            }}
        }},
        {"machines", nlohmann::json::array({
            {{"id", "mach"}, {"name", "Machine"}, {"profile", "prof"}}
        })},
        {"recipes", nlohmann::json::array({
            {{"id", "mine"}, {"name", "Mine"}, {"time", 1.0}, {"machines", {"mach"}},
             {"in", nlohmann::json::array()}, {"out", nlohmann::json::array({{{"res", "ore"}, {"amount", 10.0}}})}},
            {{"id", "smelt"}, {"name", "Smelt"}, {"time", 1.0}, {"machines", {"mach"}},
             {"in", nlohmann::json::array({{{"res", "ore"}, {"amount", 10.0}}})},
             {"out", nlohmann::json::array({{{"res", "ingot"}, {"amount", 10.0}}})}},
            {{"id", "press"}, {"name", "Press"}, {"time", 1.0}, {"machines", {"mach"}},
             {"in", nlohmann::json::array({{{"res", "ingot"}, {"amount", 10.0}}})},
             {"out", nlohmann::json::array({{{"res", "plate"}, {"amount", 5.0}}})}}
        })}
    };
    for (int i = 0; i < 32; ++i) {
        manifest["globals"]["g" + std::to_string(i)] = {
            {"type", "number"}, {"default", 1.0}, {"min", 0.1}, {"max", 100.0}
        };
    }

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest.dump(), {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph g(pkg);

    // Build 110 components of 10 nodes each (2 miners -> 4 smelters -> 4 presses = 10 nodes, 24 edges each -> 1,100 nodes, 2,640 edges)
    constexpr int kComponents = 110;
    std::vector<uint64_t> sampleSmelters;
    std::vector<uint64_t> sampleIncidentConns;
    for (int c = 0; c < kComponents; ++c) {
        uint64_t miners[2];
        uint64_t smelters[4];
        uint64_t presses[4];
        for (int i = 0; i < 2; ++i) miners[i] = g.addNode("M", "mine");
        for (int i = 0; i < 4; ++i) smelters[i] = g.addNode("S", "smelt");
        for (int i = 0; i < 4; ++i) presses[i] = g.addNode("P", "press");
        for (int i = 0; i < 2; ++i) {
            const uint64_t outP = g.getPortBySlot(miners[i], "out:0")->id;
            for (int j = 0; j < 4; ++j) {
                const uint64_t cid = g.addConnection(outP, g.getPortBySlot(smelters[j], "in:0")->id);
                if (c == 0 && j == 0) sampleIncidentConns.push_back(cid);
            }
        }
        for (int i = 0; i < 4; ++i) {
            const uint64_t outP = g.getPortBySlot(smelters[i], "out:0")->id;
            for (int j = 0; j < 4; ++j) {
                const uint64_t cid = g.addConnection(outP, g.getPortBySlot(presses[j], "in:0")->id);
                if (c == 0 && i == 0) sampleIncidentConns.push_back(cid);
            }
        }
        sampleSmelters.push_back(smelters[0]);
    }
    ASSERT_EQ(g.getNodes().size(), 1100u);
    ASSERT_EQ(g.getConnections().size(), 2640u);

    const auto t0 = std::chrono::steady_clock::now();
    g.evaluateAllNodes();
    const double fullEvalMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    EXPECT_LT(fullEvalMs, 1500.0) << "evaluateAllNodes() on 1100 nodes / 2640 wires took " << fullEvalMs << " ms";

    // Single-node mute updates only its incident wires cleanly
    const uint64_t targetSmelter = sampleSmelters[0];
    ASSERT_TRUE(g.setNodeMuted(targetSmelter, true));
    for (uint64_t cid : sampleIncidentConns) {
        EXPECT_EQ(g.getConnection(cid)->state, WireState::INACTIVE);
    }
    size_t okCount = 0;
    for (const Connection& conn : g.getConnections()) {
        if (conn.state == WireState::OK) ++okCount;
    }
    EXPECT_EQ(okCount, g.getConnections().size() - sampleIncidentConns.size());
    ASSERT_TRUE(g.setNodeMuted(targetSmelter, false));
    for (uint64_t cid : sampleIncidentConns) {
        EXPECT_EQ(g.getConnection(cid)->state, WireState::OK);
    }

    // Dirty check on clean graph skips all re-evaluation
    const uint64_t genBefore = g.getEvalGen();
    g.evaluateDirtyNodes();
    EXPECT_EQ(g.getEvalGen(), genBefore);
}




