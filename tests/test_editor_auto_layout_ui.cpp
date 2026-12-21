#include "ApplicationTestFixture.h"

namespace {

gamedata::GamePackage makeAutoLayoutUiPackage() {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "layout_ui_test", "name": "Layout UI Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore", "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" },
        { "id": "rod", "name": "Iron Rod" }
      ],
      "machines": [
        { "id": "miner", "name": "Miner" },
        { "id": "smelter", "name": "Smelter" },
        { "id": "press", "name": "Press" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] },
        { "id": "make_plate", "name": "Make Plate", "time": 1.0, "machines": ["press"],
          "in": [["ingot", 10.0]], "out": [["plate", 5.0]] },
        { "id": "make_rod", "name": "Make Rod", "time": 1.0, "machines": ["press"],
          "in": [["ingot", 10.0]], "out": [["rod", 10.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    const bool ok = gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report);
    EXPECT_TRUE(ok) << (report.errors.empty() ? "" : report.errors.front().formatted);
    return pkg;
}

} // namespace

TEST_F(ApplicationLifecycleTest, AutoArrange_WholeCanvasSelectionAndUndoRedoSymmetry) {
    const auto pkg = makeAutoLayoutUiPackage();
    FactoryNodeEditor editor(pkg, dirA / "layout_undo.fpp", "LayoutUndoTest");
    FactoryGraph* g = editor.getGraph();
    ASSERT_NE(g, nullptr);

    // Scrambled chain: Miner -> Smelter -> Press + an unselected bystander node
    const uint64_t miner = g->addNode("Miner", "mine_ore");
    const uint64_t smelter = g->addNode("Smelter", "smelt");
    const uint64_t press = g->addNode("Press", "make_plate");
    const uint64_t bystander = g->addNode("Bystander", "make_rod");

    g->setNodePosition(miner, Vec2{600.0f, 300.0f});
    g->setNodePosition(smelter, Vec2{100.0f, 50.0f});
    g->setNodePosition(press, Vec2{-300.0f, 400.0f});
    g->setNodePosition(bystander, Vec2{-900.0f, -500.0f});

    const uint64_t c1 = g->addConnection(g->getPortBySlot(miner, "out:0")->id, g->getPortBySlot(smelter, "in:0")->id);
    const uint64_t c2 = g->addConnection(g->getPortBySlot(smelter, "out:0")->id, g->getPortBySlot(press, "in:0")->id);
    ASSERT_NE(c1, static_cast<uint64_t>(-1));
    ASSERT_NE(c2, static_cast<uint64_t>(-1));

    // Give c1 custom waypoints and a label_waypoint_index to verify exact undo restoration
    const std::vector<Vec2> origWps = {Vec2{350.0f, 180.0f}, Vec2{220.0f, 120.0f}};
    ASSERT_TRUE(g->setConnectionWaypoints(c1, origWps));
    ASSERT_TRUE(g->setConnectionLabelWaypoint(c1, 1u));

    const Vec2 origMiner = g->getNode(miner)->position;
    const Vec2 origSmelter = g->getNode(smelter)->position;
    const Vec2 origPress = g->getNode(press)->position;
    const Vec2 origBystander = g->getNode(bystander)->position;

    // 0. Selection Mode with 0 or 1 selected item must be a strict no-op (never scrambles whole canvas)
    editorSelectCanvasItems(editor, {}, {}, /*append=*/false);
    EXPECT_FALSE(editor.autoArrange(/*wholeCanvasOnly=*/false));
    EXPECT_FALSE(editor.canUndo());
    EXPECT_EQ(g->getNode(miner)->position, origMiner);

    editorSelectCanvasItems(editor, {miner}, {}, /*append=*/false);
    EXPECT_FALSE(editor.autoArrange(/*wholeCanvasOnly=*/false));
    EXPECT_FALSE(editor.canUndo());
    EXPECT_EQ(g->getNode(miner)->position, origMiner);

    // 1. Selection Mode: select only Miner, Smelter, Press -> Bystander must NOT move!
    editorSelectCanvasItems(editor, {miner, smelter, press}, {}, /*append=*/false);
    ASSERT_TRUE(editor.autoArrange(/*wholeCanvasOnly=*/false));

    EXPECT_EQ(g->getNode(bystander)->position, origBystander);
    EXPECT_LT(g->getNode(miner)->position.x, g->getNode(smelter)->position.x);
    EXPECT_LT(g->getNode(smelter)->position.x, g->getNode(press)->position.x);
    EXPECT_TRUE(g->getConnection(c1)->waypoints.empty());
    EXPECT_FALSE(g->getConnection(c1)->label_waypoint_index.has_value());

    const Vec2 arrangedMiner = g->getNode(miner)->position;
    const Vec2 arrangedSmelter = g->getNode(smelter)->position;
    const Vec2 arrangedPress = g->getNode(press)->position;

    // Single Undo restores EVERY node position, connection waypoints, and label_waypoint_index!
    ASSERT_TRUE(editor.canUndo());
    editor.undo();
    EXPECT_EQ(g->getNode(miner)->position, origMiner);
    EXPECT_EQ(g->getNode(smelter)->position, origSmelter);
    EXPECT_EQ(g->getNode(press)->position, origPress);
    EXPECT_EQ(g->getNode(bystander)->position, origBystander);
    EXPECT_EQ(g->getConnection(c1)->waypoints, origWps);
    ASSERT_TRUE(g->getConnection(c1)->label_waypoint_index.has_value());
    EXPECT_EQ(*g->getConnection(c1)->label_waypoint_index, 1u);

    // Single Redo reapplies exact arranged positions and cleared waypoints
    ASSERT_TRUE(editor.canRedo());
    editor.redo();
    EXPECT_EQ(g->getNode(miner)->position, arrangedMiner);
    EXPECT_EQ(g->getNode(smelter)->position, arrangedSmelter);
    EXPECT_EQ(g->getNode(press)->position, arrangedPress);
    EXPECT_TRUE(g->getConnection(c1)->waypoints.empty());
    EXPECT_FALSE(g->getConnection(c1)->label_waypoint_index.has_value());
}

TEST_F(ApplicationLifecycleTest, AutoArrange_SubgraphCardsCrossingWaypointsAndNestedPortalsUndo) {
    const auto pkg = makeAutoLayoutUiPackage();
    FactoryNodeEditor editor(pkg, dirA / "layout_subgraphs.fpp", "LayoutSubgraphsTest");
    FactoryGraph* g = editor.getGraph();
    ASSERT_NE(g, nullptr);

    const uint64_t miner = g->addNode("Miner", "mine_ore");
    const uint64_t sgId = g->addSubgraph("Smelting", kRootSubgraphId, Vec2{800.0f, 400.0f});
    const uint64_t smelter = g->addNode("Smelter", "smelt");
    ASSERT_TRUE(g->setNodeSubgraph(smelter, sgId));
    const uint64_t press = g->addNode("Press", "make_plate");

    g->setNodePosition(miner, Vec2{1000.0f, 100.0f});
    g->setNodePosition(press, Vec2{-400.0f, 200.0f});

    const uint64_t minerOut = g->getPortBySlot(miner, "out:0")->id;
    const uint64_t pressIn = g->getPortBySlot(press, "in:0")->id;
    ASSERT_NE(g->addConnection(minerOut, g->getPortBySlot(smelter, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g->addConnection(g->getPortBySlot(smelter, "out:0")->id, pressIn), static_cast<uint64_t>(-1));

    // Attach a custom crossing waypoint on the root canvas visual link
    const SubgraphCanvasView rootView = editor.getCachedCanvasView();
    ASSERT_GE(rootView.visual_links.size(), 2u);
    const CrossingWaypointKey cwk = rootView.visual_links[0].key;
    CrossingWaypointData origCrossWp;
    origCrossWp.waypoints = {Vec2{250.0f, 250.0f}};
    origCrossWp.label_waypoint_index = 0u;
    g->setCrossingWaypoints(cwk, origCrossWp);

    const Vec2 origSgPos = g->getSubgraph(sgId)->position;

    // 1. Auto-Arrange Root canvas (moves Miner, Subgraph Card, Press, and updates crossing waypoints)
    ASSERT_TRUE(editor.autoArrange(/*wholeCanvasOnly=*/true));
    EXPECT_LT(g->getNode(miner)->position.x, g->getSubgraph(sgId)->position.x);
    EXPECT_LT(g->getSubgraph(sgId)->position.x, g->getNode(press)->position.x);
    EXPECT_EQ(g->getCrossingWaypoints(cwk), nullptr);

    // Undo restores Subgraph Card position AND crossing waypoints + label_waypoint_index
    editor.undo();
    EXPECT_EQ(g->getSubgraph(sgId)->position, origSgPos);
    ASSERT_NE(g->getCrossingWaypoints(cwk), nullptr);
    EXPECT_EQ(*g->getCrossingWaypoints(cwk), origCrossWp);

    // 2. Step into Subgraph and Auto-Arrange with incoming & outgoing Boundary Portals
    ASSERT_TRUE(editor.enterSubgraph(sgId, /*recordHistory=*/true));
    ASSERT_TRUE(g->getSubgraph(sgId)->portal_positions.empty());
    ASSERT_TRUE(editor.autoArrange(/*wholeCanvasOnly=*/true));

    const auto& portalPositions = g->getSubgraph(sgId)->portal_positions;
    ASSERT_EQ(portalPositions.count(minerOut), 1u);
    ASSERT_EQ(portalPositions.count(pressIn), 1u);
    EXPECT_LT(portalPositions.at(minerOut).x, g->getNode(smelter)->position.x);
    EXPECT_LT(g->getNode(smelter)->position.x, portalPositions.at(pressIn).x);

    // Single Undo inside subgraph removes saved portal positions (restoring auto-placed state!)
    editor.undo();
    EXPECT_TRUE(g->getSubgraph(sgId)->portal_positions.empty());
}

TEST_F(ApplicationLifecycleTest, AutoArrange_SettingsSpacingPresetPersistenceAndEffect) {
    const auto pkg = makeAutoLayoutUiPackage();
    FactoryGraph g(pkg);
    const uint64_t a = g.addNode("Miner", "mine_ore");
    const uint64_t b = g.addNode("Smelter", "smelt");
    ASSERT_NE(g.addConnection(g.getPortBySlot(a, "out:0")->id, g.getPortBySlot(b, "in:0")->id), static_cast<uint64_t>(-1));

    AutoLayoutOptions compactOpts, standardOpts, spaciousOpts;
    compactOpts.preserve_centroid = false;
    standardOpts.preserve_centroid = false;
    spaciousOpts.preserve_centroid = false;
    applyAutoLayoutSpacingPreset(compactOpts, AutoLayoutSpacing::Compact);
    applyAutoLayoutSpacingPreset(standardOpts, AutoLayoutSpacing::Standard);
    applyAutoLayoutSpacingPreset(spaciousOpts, AutoLayoutSpacing::Spacious);

    const AutoLayoutResult rCompact = computeGraphAutoLayout(g, nullptr, compactOpts);
    const AutoLayoutResult rStandard = computeGraphAutoLayout(g, nullptr, standardOpts);
    const AutoLayoutResult rSpacious = computeGraphAutoLayout(g, nullptr, spaciousOpts);

    EXPECT_LT(rCompact.bounding_box.width(), rStandard.bounding_box.width());
    EXPECT_LT(rStandard.bounding_box.width(), rSpacious.bounding_box.width());

    // Round-trip string conversion & SettingsManager persistence
    EXPECT_EQ(autoLayoutSpacingFromString(autoLayoutSpacingToString(AutoLayoutSpacing::Compact)), AutoLayoutSpacing::Compact);
    EXPECT_EQ(autoLayoutSpacingFromString(autoLayoutSpacingToString(AutoLayoutSpacing::Standard)), AutoLayoutSpacing::Standard);
    EXPECT_EQ(autoLayoutSpacingFromString(autoLayoutSpacingToString(AutoLayoutSpacing::Spacious)), AutoLayoutSpacing::Spacious);

    const AppSettings saved = SettingsManager::instance().getSettings();
    AppSettings updated = saved;
    updated.autoLayoutSpacing = AutoLayoutSpacing::Spacious;
    SettingsManager::instance().setSettings(updated);
    EXPECT_EQ(SettingsManager::instance().getSettings().autoLayoutSpacing, AutoLayoutSpacing::Spacious);
    SettingsManager::instance().setSettings(saved);
}

TEST_F(ApplicationLifecycleTest, AutoArrange_KeyboardShortcutsCtrlLAndCtrlShiftL) {
    Application app;
    const auto pkg = makeAutoLayoutUiPackage();
    auto editor = std::make_unique<FactoryNodeEditor>(pkg, dirA / "shortcut_layout.fpp", "ShortcutLayout");
    FactoryGraph* g = editor->getGraph();
    ASSERT_NE(g, nullptr);

    const uint64_t n1 = g->addNode("Miner", "mine_ore");
    const uint64_t n2 = g->addNode("Smelter", "smelt");
    const uint64_t n3 = g->addNode("Press", "make_plate");
    g->setNodePosition(n1, Vec2{800.0f, 100.0f});
    g->setNodePosition(n2, Vec2{0.0f, 300.0f});
    g->setNodePosition(n3, Vec2{-400.0f, -200.0f});
    ASSERT_NE(g->addConnection(g->getPortBySlot(n1, "out:0")->id, g->getPortBySlot(n2, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g->addConnection(g->getPortBySlot(n2, "out:0")->id, g->getPortBySlot(n3, "in:0")->id), static_cast<uint64_t>(-1));

    FactoryNodeEditor* edPtr = editor.get();
    addEditorDirectly(app, std::move(editor));

    // Render one warm-up frame so the editor window is focused
    auto runFrame = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };
    runFrame();
    runFrame();

    // Select n1 & n2 only; trigger Ctrl+L (selection arrange -> n3 stays untouched)
    const Vec2 origN3 = g->getNode(n3)->position;
    editorSelectCanvasItems(*edPtr, {n1, n2}, {}, /*append=*/false);

    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(ImGuiKey_L, true);
    runFrame();
    io.AddKeyEvent(ImGuiKey_L, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    runFrame();

    EXPECT_LT(g->getNode(n1)->position.x, g->getNode(n2)->position.x);
    EXPECT_EQ(g->getNode(n3)->position, origN3);

    // Now trigger Ctrl+Shift+L (whole canvas arrange -> arranges all 3 including n3!)
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(ImGuiMod_Shift, true);
    io.AddKeyEvent(ImGuiKey_L, true);
    runFrame();
    io.AddKeyEvent(ImGuiKey_L, false);
    io.AddKeyEvent(ImGuiMod_Shift, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    runFrame();

    EXPECT_LT(g->getNode(n1)->position.x, g->getNode(n2)->position.x);
    EXPECT_LT(g->getNode(n2)->position.x, g->getNode(n3)->position.x);
}
