#include "ApplicationTestFixture.h"

TEST_F(ApplicationLifecycleTest, SubgraphCanvas_ThemeTokensAndAccentPalette) {
    const theme::ThemePalette& dark = theme::getThemePalette("Dark");
    const theme::ThemePalette& light = theme::getThemePalette("Light");

    EXPECT_TRUE(dark.isDark);
    EXPECT_FALSE(light.isDark);

    // Distinct non-transparent subgraph and portal surface tokens in both themes
    EXPECT_GT(dark.subgraphBg.w, 0.5f);
    EXPECT_GT(dark.subgraphHeaderBg.w, 0.5f);
    EXPECT_GT(dark.subgraphBorder.w, 0.5f);
    EXPECT_GT(dark.subgraphStackedBorder.w, 0.5f);
    EXPECT_GT(dark.portalBg.w, 0.5f);
    EXPECT_GT(dark.portalIncomingAccent.w, 0.5f);
    EXPECT_GT(dark.portalOutgoingAccent.w, 0.5f);

    EXPECT_GT(light.subgraphBg.w, 0.5f);
    EXPECT_GT(light.subgraphHeaderBg.w, 0.5f);
    EXPECT_GT(light.portalBg.w, 0.5f);
    EXPECT_NE(dark.subgraphBg.x, light.subgraphBg.x);

    // Curated 8-color accent palette (Default + 7 named colors)
    const auto& presets = theme::getSubgraphAccentPresets();
    ASSERT_EQ(presets.size(), 8u);
    EXPECT_STREQ(presets[0].key, "");
    EXPECT_STREQ(presets[0].label, "Default");

    // Default / empty / invalid fall back to palette.accent
    const ImVec4 darkDef = theme::resolveSubgraphAccentColor(dark, "");
    EXPECT_FLOAT_EQ(darkDef.x, dark.accent.x);
    EXPECT_FLOAT_EQ(darkDef.y, dark.accent.y);
    EXPECT_FLOAT_EQ(darkDef.z, dark.accent.z);

    const ImVec4 lightDef = theme::resolveSubgraphAccentColor(light, "default");
    EXPECT_FLOAT_EQ(lightDef.x, light.accent.x);
    EXPECT_FLOAT_EQ(lightDef.z, light.accent.z);

    const ImVec4 badFallback = theme::resolveSubgraphAccentColor(dark, "not_a_color");
    EXPECT_FLOAT_EQ(badFallback.x, dark.accent.x);

    // Named preset resolves case-insensitively and adapts luminance between Dark+ and Light+
    const ImVec4 darkTeal = theme::resolveSubgraphAccentColor(dark, "teal");
    const ImVec4 darkTealUpper = theme::resolveSubgraphAccentColor(dark, "TEAL");
    const ImVec4 lightTeal = theme::resolveSubgraphAccentColor(light, "teal");
    EXPECT_FLOAT_EQ(darkTeal.x, darkTealUpper.x);
    EXPECT_FLOAT_EQ(darkTeal.y, darkTealUpper.y);
    EXPECT_FLOAT_EQ(darkTeal.z, darkTealUpper.z);
    EXPECT_NE(darkTeal.y, lightTeal.y);

    // Custom hex color parsing
    const ImVec4 custom = theme::resolveSubgraphAccentColor(dark, "#33AAFF");
    EXPECT_NEAR(custom.x, 0x33 / 255.0f, 1e-3f);
    EXPECT_NEAR(custom.y, 0xAA / 255.0f, 1e-3f);
    EXPECT_NEAR(custom.z, 0xFF / 255.0f, 1e-3f);
    EXPECT_FLOAT_EQ(custom.w, 1.0f);
}

TEST_F(ApplicationLifecycleTest, SubgraphCanvas_RenderCardsPortalsBundledLinksCullingAndFlowLod) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_render_test", "name": "Subgraph Render Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore", "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "metrics": {
        "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "display": ["totals", "body"] }
      },
      "profiles": {
        "powered": { "metrics": { "power": { "value": "node.machines * 4.0" } } }
      },
      "machines": [
        { "id": "miner", "name": "Miner", "profile": "powered" },
        { "id": "smelter", "name": "Smelter", "profile": "powered" },
        { "id": "press", "name": "Press", "profile": "powered" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] },
        { "id": "make_plate", "name": "Make Plate", "time": 1.0, "machines": ["press"],
          "in": [["ingot", 10.0]], "out": [["plate", 5.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "sg_render.fpp", "SubgraphRenderTest");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    // Root Miner -> Subgraph "Smelting" (containing 2 parallel Smelters -> bundled visual link) -> Root Press
    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{40.0f, 120.0f}));
    const uint64_t sgSmelt = graph->addSubgraph("Smelting", kRootSubgraphId, Vec2{320.0f, 100.0f});
    ASSERT_TRUE(graph->setSubgraphAccentColor(sgSmelt, "teal"));
    const uint64_t smelter1 = graph->addNode("Smelter 1", "smelt");
    ASSERT_TRUE(graph->setNodePosition(smelter1, Vec2{180.0f, 80.0f}));
    const uint64_t smelter2 = graph->addNode("Smelter 2", "smelt");
    ASSERT_TRUE(graph->setNodePosition(smelter2, Vec2{180.0f, 220.0f}));
    ASSERT_TRUE(graph->setNodeSubgraph(smelter1, sgSmelt));
    ASSERT_TRUE(graph->setNodeSubgraph(smelter2, sgSmelt));
    const uint64_t pressId = graph->addNode("Press", "make_plate");
    ASSERT_TRUE(graph->setNodePosition(pressId, Vec2{640.0f, 120.0f}));

    // Far-off subgraph & node that must be viewport-culled at 1.0x zoom
    const uint64_t sgFar = graph->addSubgraph("FarOff", kRootSubgraphId, Vec2{8000.0f, 8000.0f});
    const uint64_t farMiner = graph->addNode("Far Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(farMiner, Vec2{7600.0f, 8000.0f}));
    const uint64_t farSmelter = graph->addNode("Far Smelter", "smelt");
    ASSERT_TRUE(graph->setNodePosition(farSmelter, Vec2{0.0f, 0.0f}));
    ASSERT_TRUE(graph->setNodeSubgraph(farSmelter, sgFar));

    // Parallel crossing wires: Miner -> Smelter 1 & Miner -> Smelter 2 (bundle into 1 visual link on Root)
    ASSERT_NE(graph->addConnection(graph->getNode(minerId)->output_ports[0],
                                   graph->getNode(smelter1)->input_ports[0]), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(graph->getNode(minerId)->output_ports[0],
                                   graph->getNode(smelter2)->input_ports[0]), static_cast<uint64_t>(-1));
    // Single crossing wire out: Smelter 1 -> Press (Smelter 2 output stays unwired -> mixed proxy pin!)
    ASSERT_NE(graph->addConnection(graph->getNode(smelter1)->output_ports[0],
                                   graph->getNode(pressId)->input_ports[0]), static_cast<uint64_t>(-1));
    // Far-off crossing wire
    ASSERT_NE(graph->addConnection(graph->getNode(farMiner)->output_ports[0],
                                   graph->getNode(farSmelter)->input_ports[0]), static_cast<uint64_t>(-1));

    // Set target on Press output so solver produces non-zero flows & metrics
    ASSERT_TRUE(graph->setPortConstraint(graph->getNode(pressId)->output_ports[0], 10.0));
    EXPECT_EQ(editor.getSolver()->solve(*graph).status, FactorySolver::SolverResultStatus::SUCCESS);

    ed::SetCurrentEditor(editor.getContext());
    ed::GetStyle().FlowDuration = 1.0f;
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);

    AppSettings settings = SettingsManager::instance().getSettings();
    const NodeDensity origDensity = settings.nodeDensity;

    // Render across Minimal, Default, Detailed densities and verify deterministic Subgraph::size sync
    for (NodeDensity d : {NodeDensity::Minimal, NodeDensity::Default, NodeDensity::Detailed}) {
        settings.nodeDensity = d;
        SettingsManager::instance().setSettings(settings);
        renderEditorFrame(editor);
        renderEditorFrame(editor);

        const SubgraphCanvasView& view = editor.getCachedCanvasView();
        auto cardIt = std::find_if(view.subgraph_cards.begin(), view.subgraph_cards.end(),
                                   [&](const SubgraphCardView& c) { return c.subgraph_id == sgSmelt; });
        ASSERT_NE(cardIt, view.subgraph_cards.end());
        const NodeLayout expectedLayout = computeSubgraphCardLayout(*cardIt, d);
        const Subgraph* sgPtr = graph->getSubgraph(sgSmelt);
        ASSERT_NE(sgPtr, nullptr);
        EXPECT_NEAR(sgPtr->size.x, expectedLayout.size.x, 0.5f);
        EXPECT_NEAR(sgPtr->size.y, expectedLayout.size.y, 0.5f);
    }

    settings.nodeDensity = NodeDensity::Default;
    SettingsManager::instance().setSettings(settings);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // Viewport culling: only the 2 near crossing visual links are visible (FarOff is culled!)
    EXPECT_EQ(editor.getVisibleConnectionIds().size(), 0u);
    EXPECT_EQ(editor.getVisibleVisualLinkIndices().size(), 2u);

    // Idle frame must not rebuild SubgraphCanvasView or connection bounds
    const size_t viewRebuildsBefore = editor.getCanvasViewRebuildCount();
    const size_t boundsRebuildsBefore = editor.getConnectionBoundsRebuildCount();
    renderEditorFrame(editor);
    EXPECT_EQ(editor.getCanvasViewRebuildCount(), viewRebuildsBefore);
    EXPECT_EQ(editor.getConnectionBoundsRebuildCount(), boundsRebuildsBefore);

    // showFlow() activates flow on visible visual links with zoom LOD & clean expiry
    auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor.getContext());
    ASSERT_NE(detail, nullptr);
    const auto& flowCtrl = detail->GetFlowAnimationController();
    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;

    editor.showFlow();
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), 2u);
    renderEditorFrame(editor);
    EXPECT_GT(flowCtrl.GetLastFrameGlowDraws(), 0u);
    EXPECT_GT(flowCtrl.GetLastFrameMarkerDraws(), 0u);

    // Simplified silhouette LOD (< 0.15x zoom) renders cleanly and skips flow draw
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.10f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    EXPECT_EQ(flowCtrl.GetLastFrameGlowDraws(), 0u);
    EXPECT_EQ(flowCtrl.GetLastFrameMarkerDraws(), 0u);

    // Expire flow animations -> 0 leaks
    io.DeltaTime = 1.5f;
    renderEditorFrame(editor);
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), 0u);
    EXPECT_EQ(detail->GetLiveAnimationCount(), 0u);

    // Switch into "Smelting" subgraph and verify Boundary Portals & portal visual links render
    io.DeltaTime = 1.0f / 60.0f;
    ASSERT_TRUE(editor.setActiveSubgraphId(sgSmelt));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(-200.0f, -100.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    const SubgraphCanvasView& innerView = editor.getCachedCanvasView();
    EXPECT_EQ(innerView.active_subgraph_id, sgSmelt);
    EXPECT_EQ(innerView.direct_node_ids.size(), 2u);
    EXPECT_EQ(innerView.portals.size(), 2u); // 1 incoming (Miner), 1 outgoing (Press)
    EXPECT_EQ(innerView.visual_links.size(), 3u); // Miner->Smelter1, Miner->Smelter2, Smelter1->Press
    EXPECT_EQ(editor.getVisibleVisualLinkIndices().size(), 3u);

    // selectAll() inside subgraph selects direct inner nodes + boundary portals cleanly
    ed::SetCurrentEditor(editor.getContext());
    editor.selectAll();
    ed::SetCurrentEditor(nullptr);
    EXPECT_EQ(editor.getSelectedNodeIds().size(), 2u);
    EXPECT_EQ(editor.getSelectedPortalIds().size(), 2u);
    EXPECT_TRUE(editor.getSelectedSubgraphIds().empty());

    settings.nodeDensity = origDensity;
    SettingsManager::instance().setSettings(settings);
}

TEST_F(ApplicationLifecycleTest, SubgraphCanvas_CrossingWaypointsAndMultiDragCoTranslation) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_wp_drag_test", "name": "Subgraph Waypoint Drag Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore", "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "machines": [
        { "id": "miner", "name": "Miner" },
        { "id": "smelter", "name": "Smelter" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "sg_wp_drag.fpp", "SubgraphWpDragTest");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{60.0f, 120.0f}));
    const uint64_t sgId = graph->addSubgraph("Smelting", kRootSubgraphId, Vec2{360.0f, 120.0f});
    const uint64_t smelterId = graph->addNode("Smelter", "smelt");
    ASSERT_TRUE(graph->setNodePosition(smelterId, Vec2{220.0f, 120.0f}));
    ASSERT_TRUE(graph->setNodeSubgraph(smelterId, sgId));
    ASSERT_NE(graph->addConnection(graph->getNode(minerId)->output_ports[0],
                                   graph->getNode(smelterId)->input_ports[0]), static_cast<uint64_t>(-1));

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // Find the Root crossing visual link key and add a crossing waypoint on Root canvas
    const SubgraphCanvasView& rootView = editor.getCachedCanvasView();
    ASSERT_EQ(rootView.visual_links.size(), 1u);
    const CrossingWaypointKey rootKey = rootView.visual_links[0].key;
    const Vec2 initialWp{240.0f, 200.0f};
    CrossingWaypointData initWpData;
    initWpData.waypoints = {initialWp};
    initWpData.label_waypoint_index = 0u;
    graph->setCrossingWaypoints(rootKey, initWpData);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // Multi-select Miner (RealNode) + Smelting (SubgraphCard) and drag them together via mouse
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toNodeId(minerId), /*append=*/false);
    ed::SelectNode(IdUtils::toSubgraphNodeId(sgId), /*append=*/true);
    const ImVec2 minerScreen = ed::CanvasToScreen(ImVec2(
        graph->getNode(minerId)->position.x + graph->getNode(minerId)->size.x * 0.5f,
        graph->getNode(minerId)->position.y + graph->getNode(minerId)->size.y * 0.5f));
    ed::SetCurrentEditor(nullptr);

    const Vec2 minerStart = graph->getNode(minerId)->position;
    const Vec2 sgStart = graph->getSubgraph(sgId)->position;
    const size_t undoBeforeRootDrag = getEditorUndoStackSize(editor);

    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;
    io.AddMousePosEvent(minerScreen.x, minerScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMousePosEvent(minerScreen.x + 64.0f, minerScreen.y + 40.0f);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // Live co-translation during drag: node, subgraph card, AND crossing waypoint all moved!
    const Vec2 liveMinerPos = graph->getNode(minerId)->position;
    const Vec2 liveSgPos = graph->getSubgraph(sgId)->position;
    const CrossingWaypointData* liveWp = graph->getCrossingWaypoints(rootKey);
    ASSERT_NE(liveWp, nullptr);
    ASSERT_EQ(liveWp->waypoints.size(), 1u);
    EXPECT_GT(liveMinerPos.x, minerStart.x + 25.0f);
    EXPECT_GT(liveSgPos.x, sgStart.x + 25.0f);
    EXPECT_GT(liveWp->waypoints[0].x, initialWp.x + 25.0f);
    EXPECT_GT(liveWp->waypoints[0].y, initialWp.y + 15.0f);

    // Release -> commits single composite undo command
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    const Vec2 finalMinerPos = graph->getNode(minerId)->position;
    const Vec2 finalSgPos = graph->getSubgraph(sgId)->position;
    const Vec2 finalWp = graph->getCrossingWaypoints(rootKey)->waypoints[0];
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeRootDrag + 1);
    EXPECT_NEAR(finalWp.x - initialWp.x, finalMinerPos.x - minerStart.x, 1.5f);
    EXPECT_NEAR(finalWp.y - initialWp.y, finalMinerPos.y - minerStart.y, 1.5f);

    // Undo restores node, subgraph card, AND crossing waypoint verbatim; redo re-applies all 3
    editor.undo();
    EXPECT_EQ(graph->getNode(minerId)->position, minerStart);
    EXPECT_EQ(graph->getSubgraph(sgId)->position, sgStart);
    ASSERT_NE(graph->getCrossingWaypoints(rootKey), nullptr);
    EXPECT_EQ(graph->getCrossingWaypoints(rootKey)->waypoints[0], initialWp);
    EXPECT_EQ(graph->getCrossingWaypoints(rootKey)->label_waypoint_index, 0u);

    editor.redo();
    EXPECT_EQ(graph->getNode(minerId)->position, finalMinerPos);
    EXPECT_EQ(graph->getSubgraph(sgId)->position, finalSgPos);
    EXPECT_EQ(graph->getCrossingWaypoints(rootKey)->waypoints[0], finalWp);

    // Part 2: Step into Smelting subgraph, drag auto-placed Boundary Portal + inner Smelter together
    ASSERT_TRUE(editor.setActiveSubgraphId(sgId));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(-120.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    const SubgraphCanvasView& innerView = editor.getCachedCanvasView();
    ASSERT_EQ(innerView.portals.size(), 1u);
    ASSERT_EQ(innerView.visual_links.size(), 1u);
    const uint64_t peerPortId = innerView.portals[0].peer_port_id;
    EXPECT_FALSE(innerView.portals[0].has_saved_position);
    EXPECT_TRUE(graph->getSubgraph(sgId)->portal_positions.empty());

    const CrossingWaypointKey innerKey = innerView.visual_links[0].key;
    const Vec2 innerInitWp{120.0f, 180.0f};
    graph->setCrossingWaypoints(innerKey, CrossingWaypointData{{innerInitWp}, std::nullopt});
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    const Vec2 smelterStart = graph->getNode(smelterId)->position;
    const Vec2 portalStart = innerView.portals[0].position;
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toPortalNodeId(peerPortId), /*append=*/false);
    ed::SelectNode(IdUtils::toNodeId(smelterId), /*append=*/true);
    const ImVec2 smelterScreen = ed::CanvasToScreen(ImVec2(
        smelterStart.x + graph->getNode(smelterId)->size.x * 0.5f,
        smelterStart.y + graph->getNode(smelterId)->size.y * 0.5f));
    ed::SetCurrentEditor(nullptr);

    const size_t undoBeforeInnerDrag = getEditorUndoStackSize(editor);
    io.AddMousePosEvent(smelterScreen.x, smelterScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMousePosEvent(smelterScreen.x + 50.0f, smelterScreen.y + 30.0f);
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    // Portal position is now persisted, Smelter moved, and inner crossing waypoint co-translated
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeInnerDrag + 1);
    const auto& portalPositions = graph->getSubgraph(sgId)->portal_positions;
    ASSERT_TRUE(portalPositions.contains(peerPortId));
    EXPECT_GT(portalPositions.at(peerPortId).x, portalStart.x + 20.0f);
    const CrossingWaypointData* movedInnerWp = graph->getCrossingWaypoints(innerKey);
    ASSERT_NE(movedInnerWp, nullptr);
    EXPECT_GT(movedInnerWp->waypoints[0].x, innerInitWp.x + 20.0f);

    // Undo restores Smelter, inner crossing waypoint, AND clears saved portal position back to auto-placed!
    editor.undo();
    EXPECT_EQ(graph->getNode(smelterId)->position, smelterStart);
    EXPECT_FALSE(graph->getSubgraph(sgId)->portal_positions.contains(peerPortId));
    ASSERT_NE(graph->getCrossingWaypoints(innerKey), nullptr);
    EXPECT_EQ(graph->getCrossingWaypoints(innerKey)->waypoints[0], innerInitWp);

    // Verify Root canvas waypoint was completely unaffected by inner subgraph edits
    EXPECT_EQ(graph->getCrossingWaypoints(rootKey)->waypoints[0], finalWp);

    // Part 3: Interactive crossing waypoint drag + Delete on inner visual link
    ed::SetCurrentEditor(editor.getContext());
    const ImVec2 wpScreen = ed::CanvasToScreen(ImVec2(innerInitWp.x, innerInitWp.y));
    ed::SetCurrentEditor(nullptr);

    const size_t undoBeforeWpDrag = getEditorUndoStackSize(editor);
    io.AddMousePosEvent(wpScreen.x, wpScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMousePosEvent(wpScreen.x + 35.0f, wpScreen.y - 25.0f);
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    ASSERT_NE(graph->getCrossingWaypoints(innerKey), nullptr);
    const Vec2 draggedWpPos = graph->getCrossingWaypoints(innerKey)->waypoints[0];
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeWpDrag + 1);
    EXPECT_GT(draggedWpPos.x, innerInitWp.x + 15.0f);
    EXPECT_LT(draggedWpPos.y, innerInitWp.y - 10.0f);

    // Undo/redo on crossing waypoint drag
    editor.undo();
    EXPECT_EQ(graph->getCrossingWaypoints(innerKey)->waypoints[0], innerInitWp);
    editor.redo();
    EXPECT_EQ(graph->getCrossingWaypoints(innerKey)->waypoints[0], draggedWpPos);

    // Press Delete while crossing waypoint is selected -> removes it with undo/redo
    const size_t undoBeforeWpDel = getEditorUndoStackSize(editor);
    io.AddKeyEvent(ImGuiKey_Delete, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Delete, false);
    renderEditorFrame(editor);

    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeWpDel + 1);
    EXPECT_EQ(graph->getCrossingWaypoints(innerKey), nullptr);

    editor.undo();
    ASSERT_NE(graph->getCrossingWaypoints(innerKey), nullptr);
    EXPECT_EQ(graph->getCrossingWaypoints(innerKey)->waypoints[0], draggedWpPos);
}

TEST_F(ApplicationLifecycleTest, SubgraphActions_GroupUngroupNewMoveMuteAndDelete) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_actions_test", "name": "Subgraph Actions Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" },
        { "id": "press",   "name": "Press" }
      ],
      "recipes": [
        { "id": "mine_ore",   "name": "Mine Ore",   "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt",      "name": "Smelt",      "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] },
        { "id": "make_plate", "name": "Make Plate", "time": 1.0, "machines": ["press"],
          "in": [["ingot", 10.0]], "out": [["plate", 5.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "sg_actions.fpp", "SubgraphActionsTest");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    const uint64_t smelter1 = graph->addNode("Smelter 1", "smelt");
    const uint64_t smelter2 = graph->addNode("Smelter 2", "smelt");
    const uint64_t pressId = graph->addNode("Press", "make_plate");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{40.0f, 120.0f}));
    ASSERT_TRUE(graph->setNodePosition(smelter1, Vec2{260.0f, 80.0f}));
    ASSERT_TRUE(graph->setNodePosition(smelter2, Vec2{260.0f, 220.0f}));
    ASSERT_TRUE(graph->setNodePosition(pressId, Vec2{520.0f, 120.0f}));

    const uint64_t minerOut = graph->getNode(minerId)->output_ports[0];
    const uint64_t s1In = graph->getNode(smelter1)->input_ports[0];
    const uint64_t s2In = graph->getNode(smelter2)->input_ports[0];
    const uint64_t s1Out = graph->getNode(smelter1)->output_ports[0];
    const uint64_t pressIn = graph->getNode(pressId)->input_ports[0];
    const uint64_t pressOut = graph->getNode(pressId)->output_ports[0];

    ASSERT_NE(graph->addConnection(minerOut, s1In), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(minerOut, s2In), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(s1Out, pressIn), static_cast<uint64_t>(-1));
    ASSERT_TRUE(graph->setPortConstraint(pressOut, 5.0));
    EXPECT_EQ(editor.getSolver()->solve(*graph).status, FactorySolver::SolverResultStatus::SUCCESS);
    const double basePressRate = graph->getPort(pressOut)->rate;
    EXPECT_NEAR(basePressRate, 5.0, 1e-6);

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // 1. "New Subgraph" creates empty container, selects it, undo/redo works
    const uint64_t emptySgId = editor.createEmptySubgraphAt(Vec2{720.0f, 120.0f});
    ASSERT_NE(emptySgId, kRootSubgraphId);
    ASSERT_NE(graph->getSubgraph(emptySgId), nullptr);
    EXPECT_EQ(graph->getSubgraph(emptySgId)->name, "Subgraph 1");
    EXPECT_EQ(editor.getSelectedSubgraphIds(), std::vector<uint64_t>{emptySgId});
    editor.undo();
    EXPECT_EQ(graph->getSubgraph(emptySgId), nullptr);
    editor.redo();
    ASSERT_NE(graph->getSubgraph(emptySgId), nullptr);

    // 2. Ctrl+G (groupSelectedIntoSubgraph): smart auto-name ("Iron Ingot"), selects new Subgraph Card, solver invariant
    editor.selectNodes({smelter1, smelter2}, /*append=*/false);
    const uint64_t groupedSgId = editor.groupSelectedIntoSubgraph();
    ASSERT_NE(groupedSgId, kRootSubgraphId);
    ASSERT_NE(graph->getSubgraph(groupedSgId), nullptr);
    EXPECT_EQ(graph->getSubgraph(groupedSgId)->name, "Iron Ingot");
    EXPECT_EQ(graph->getNode(smelter1)->subgraph_id, groupedSgId);
    EXPECT_EQ(graph->getNode(smelter2)->subgraph_id, groupedSgId);
    EXPECT_EQ(editor.getSelectedSubgraphIds(), std::vector<uint64_t>{groupedSgId});
    EXPECT_NEAR(graph->getPort(pressOut)->rate, basePressRate, 1e-6);

    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // 3. M (toggleMuteSelectedNodes) on mixed RealNode (Miner) + SubgraphCard (Iron Ingot) selection
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toNodeId(minerId), /*append=*/false);
    ed::SelectNode(IdUtils::toSubgraphNodeId(groupedSgId), /*append=*/true);
    ed::SetCurrentEditor(nullptr);
    const size_t undoBeforeMute = getEditorUndoStackSize(editor);
    editor.toggleMuteSelectedNodes();
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeMute + 1);
    EXPECT_TRUE(graph->getNode(minerId)->muted);
    EXPECT_TRUE(graph->getSubgraph(groupedSgId)->muted);
    EXPECT_TRUE(graph->isNodeEffectivelyMuted(smelter1));
    EXPECT_FALSE(graph->getNode(smelter1)->muted); // Inner node's own muted flag preserved!
    EXPECT_NEAR(graph->getNode(minerId)->machine_count, 0.0, 1e-6);
    EXPECT_NEAR(graph->getNode(smelter1)->machine_count, 0.0, 1e-6);
    EXPECT_NEAR(graph->getPort(s1Out)->rate, 0.0, 1e-6);

    // Press M again -> unmutes both in 1 command and restores solved flow
    editor.toggleMuteSelectedNodes();
    EXPECT_FALSE(graph->getNode(minerId)->muted);
    EXPECT_FALSE(graph->getSubgraph(groupedSgId)->muted);
    EXPECT_GT(graph->getPort(s1Out)->rate, 1.0);
    EXPECT_NEAR(graph->getPort(pressOut)->rate, basePressRate, 1e-6);

    // 4. Move to Subgraph & Move to Parent (with cycle prevention)
    EXPECT_FALSE(editor.moveItemsToSubgraph(groupedSgId, {}, {groupedSgId})); // Self-parent rejected
    EXPECT_TRUE(editor.moveItemsToSubgraph(emptySgId, {pressId}, {}));
    EXPECT_EQ(graph->getNode(pressId)->subgraph_id, emptySgId);
    EXPECT_TRUE(graph->connectionExists(s1Out, pressIn)); // Wires preserved!
    EXPECT_TRUE(editor.moveItemsToSubgraph(kRootSubgraphId, {pressId}, {}));
    EXPECT_EQ(graph->getNode(pressId)->subgraph_id, kRootSubgraphId);

    // 5. Delete bundled VisualLink (Miner -> Smelter 1 & 2) + its crossing waypoint via Delete key
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    const SubgraphCanvasView& rootView = editor.getCachedCanvasView();
    const VisualLinkView* bundledVl = nullptr;
    for (const VisualLinkView& vl : rootView.visual_links) {
        if (vl.is_bundled()) {
            bundledVl = &vl;
            break;
        }
    }
    ASSERT_NE(bundledVl, nullptr);
    ASSERT_EQ(bundledVl->connection_ids.size(), 2u);
    const CrossingWaypointKey bundledKey = bundledVl->key;
    graph->setCrossingWaypoints(bundledKey, CrossingWaypointData{{Vec2{160.0f, 150.0f}}, 0u});
    renderEditorFrame(editor);

    // Focus the canvas window once so keyboard Delete is routed to the editor
    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;
    io.AddMousePosEvent(12.0f, 12.0f);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    const ed::LinkId bundledEdLink = IdUtils::toVisualLinkId(
        const_cast<SubgraphHandleTable&>(editor.getSubgraphHandleTable()).internVisualLink(bundledKey));
    ed::SetCurrentEditor(editor.getContext());
    ed::ClearSelection();
    ed::SelectLink(bundledEdLink, /*append=*/false);
    ed::SetCurrentEditor(nullptr);

    const size_t undoBeforeDelLink = getEditorUndoStackSize(editor);
    io.AddKeyEvent(ImGuiKey_Delete, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Delete, false);
    renderEditorFrame(editor);

    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeDelLink + 1);
    EXPECT_FALSE(graph->connectionExists(minerOut, s1In));
    EXPECT_FALSE(graph->connectionExists(minerOut, s2In));
    EXPECT_EQ(graph->getCrossingWaypoints(bundledKey), nullptr);

    // Undo restores both parallel wires AND crossing waypoint!
    editor.undo();
    EXPECT_TRUE(graph->connectionExists(minerOut, s1In));
    EXPECT_TRUE(graph->connectionExists(minerOut, s2In));
    ASSERT_NE(graph->getCrossingWaypoints(bundledKey), nullptr);

    // 6. Step inside Iron Ingot and Delete a Boundary Portal Card -> disconnects its wires & clears portal position
    ASSERT_TRUE(editor.setActiveSubgraphId(groupedSgId));
    ASSERT_TRUE(graph->setSubgraphPortalPosition(groupedSgId, minerOut, Vec2{-200.0f, 100.0f}));
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toPortalNodeId(minerOut), /*append=*/false);
    ed::SetCurrentEditor(nullptr);
    const size_t undoBeforeDelPortal = getEditorUndoStackSize(editor);
    io.AddKeyEvent(ImGuiKey_Delete, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Delete, false);
    renderEditorFrame(editor);

    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeDelPortal + 1);
    EXPECT_FALSE(graph->connectionExists(minerOut, s1In));
    EXPECT_FALSE(graph->connectionExists(minerOut, s2In));
    EXPECT_FALSE(graph->getSubgraph(groupedSgId)->portal_positions.contains(minerOut));

    editor.undo();
    EXPECT_TRUE(graph->connectionExists(minerOut, s1In));
    EXPECT_TRUE(graph->connectionExists(minerOut, s2In));
    EXPECT_TRUE(graph->getSubgraph(groupedSgId)->portal_positions.contains(minerOut));

    // 7. Return to Root: Delete Subgraph Card deletes entire subtree & wires (S11), undo restores all!
    ASSERT_TRUE(editor.setActiveSubgraphId(kRootSubgraphId));
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toSubgraphNodeId(groupedSgId), /*append=*/false);
    ed::SetCurrentEditor(nullptr);
    const size_t undoBeforeDelSg = getEditorUndoStackSize(editor);
    io.AddKeyEvent(ImGuiKey_Delete, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Delete, false);
    renderEditorFrame(editor);

    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeDelSg + 1);
    EXPECT_EQ(graph->getSubgraph(groupedSgId), nullptr);
    EXPECT_EQ(graph->getNode(smelter1), nullptr);
    EXPECT_EQ(graph->getNode(smelter2), nullptr);

    editor.undo();
    ASSERT_NE(graph->getSubgraph(groupedSgId), nullptr);
    ASSERT_NE(graph->getNode(smelter1), nullptr);
    ASSERT_NE(graph->getNode(smelter2), nullptr);
    EXPECT_TRUE(graph->connectionExists(minerOut, s1In));
    EXPECT_TRUE(graph->connectionExists(s1Out, pressIn));

    // 8. Ctrl+Shift+G (ungroupSelectedSubgraphs) on muted subgraph bakes mute onto direct children & selects them
    executeEditorCommand(editor, std::make_unique<ToggleSubgraphMutedCommand>(groupedSgId, false, true));
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toSubgraphNodeId(groupedSgId), /*append=*/false);
    ed::SetCurrentEditor(nullptr);
    ASSERT_TRUE(editor.ungroupSelectedSubgraphs());
    EXPECT_EQ(graph->getSubgraph(groupedSgId), nullptr);
    EXPECT_EQ(graph->getNode(smelter1)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(graph->getNode(smelter2)->subgraph_id, kRootSubgraphId);
    EXPECT_TRUE(graph->getNode(smelter1)->muted);
    EXPECT_TRUE(graph->getNode(smelter2)->muted);
    EXPECT_EQ(editor.getSelectedNodeIds().size(), 2u);
}

TEST_F(ApplicationLifecycleTest, SubgraphWiring_ProxyPinCardBodyPortalAndPortChooser) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_wiring_test", "name": "Subgraph Wiring Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" },
        { "id": "press",   "name": "Press" }
      ],
      "recipes": [
        { "id": "mine_ore",   "name": "Mine Ore",   "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt",      "name": "Smelt",      "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] },
        { "id": "make_plate", "name": "Make Plate", "time": 1.0, "machines": ["press"],
          "in": [["ingot", 10.0]], "out": [["plate", 5.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "sg_wiring.fpp", "SubgraphWiringTest");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{40.0f, 120.0f}));

    // Subgraph 1: Single Smelter (1:1 auto-connect via proxy pin)
    const uint64_t sgSingle = graph->addSubgraph("Single Smelt", kRootSubgraphId, Vec2{320.0f, 80.0f});
    const uint64_t sSingle = graph->addNode("Single Smelter", "smelt");
    ASSERT_TRUE(graph->setNodePosition(sSingle, Vec2{220.0f, 100.0f}));
    ASSERT_TRUE(graph->setNodeSubgraph(sSingle, sgSingle));

    // Subgraph 2: Two Smelters (1:N -> Card-Body Drop opens Port Chooser!)
    const uint64_t sgMulti = graph->addSubgraph("Dual Smelt", kRootSubgraphId, Vec2{320.0f, 260.0f});
    const uint64_t sMultiA = graph->addNode("Smelter A", "smelt");
    const uint64_t sMultiB = graph->addNode("Smelter B", "smelt");
    ASSERT_TRUE(graph->setNodePosition(sMultiA, Vec2{200.0f, 80.0f}));
    ASSERT_TRUE(graph->setNodePosition(sMultiB, Vec2{200.0f, 220.0f}));
    ASSERT_TRUE(graph->setNodeSubgraph(sMultiA, sgMulti));
    ASSERT_TRUE(graph->setNodeSubgraph(sMultiB, sgMulti));
    // Hide unwired pins on sgMulti to prove Card-Body Drop reaches hidden inner ports!
    ASSERT_TRUE(graph->setSubgraphHideUnwiredPins(sgMulti, true));

    const uint64_t minerOut = graph->getNode(minerId)->output_ports[0];
    const uint64_t sSingleIn = graph->getNode(sSingle)->input_ports[0];
    const uint64_t sSingleOut = graph->getNode(sSingle)->output_ports[0];
    const uint64_t sMultiAIn = graph->getNode(sMultiA)->input_ports[0];
    const uint64_t sMultiBIn = graph->getNode(sMultiB)->input_ports[0];

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    auto getPinScreenCenter = [&](ed::PinId pid) -> ImVec2 {
        auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor.getContext());
        ed::Detail::Pin* pin = detail ? detail->FindPin(pid) : nullptr;
        if (!pin) return ImVec2(0.0f, 0.0f);
        ed::SetCurrentEditor(editor.getContext());
        const ImVec2 sc = ed::CanvasToScreen(pin->m_Bounds.GetCenter());
        ed::SetCurrentEditor(nullptr);
        return sc;
    };

    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;

    auto dragMouse = [&](const ImVec2& from, const ImVec2& to) {
        // Advance time past ImGui's double-click window so consecutive drags from the same pin aren't treated as double-click
        io.DeltaTime = 0.5f;
        renderEditorFrame(editor);
        io.DeltaTime = 1.0f / 60.0f;

        io.AddMousePosEvent(from.x, from.y);
        renderEditorFrame(editor);
        io.AddMouseButtonEvent(0, true);
        renderEditorFrame(editor);
        io.AddMousePosEvent(to.x, to.y);
        renderEditorFrame(editor);
        renderEditorFrame(editor);
        renderEditorFrame(editor);
        io.AddMouseButtonEvent(0, false);
        renderEditorFrame(editor);
        renderEditorFrame(editor);
        renderEditorFrame(editor);
    };

    // 1. RealPin -> ProxyPin (1 match -> auto-connects immediately!)
    const uint64_t singleOreProxyId =
        const_cast<SubgraphHandleTable&>(editor.getSubgraphHandleTable()).internProxyPin(
            ProxyPinHandleKey{sgSingle, /*is_output=*/false, "ore"});
    const ImVec2 minerPinScreen = getPinScreenCenter(IdUtils::toPinId(minerOut));
    const ImVec2 singleProxyScreen = getPinScreenCenter(IdUtils::toProxyPinId(singleOreProxyId));

    dragMouse(minerPinScreen, singleProxyScreen);

    EXPECT_TRUE(graph->connectionExists(minerOut, sSingleIn));
    EXPECT_FALSE(editor.isSubgraphPortChooserOpen());

    // 2. RealPin -> Subgraph Card Body (hidden unwired pins, 2 matches -> opens Port Chooser!)
    const Subgraph* multiSgPtr = graph->getSubgraph(sgMulti);
    ASSERT_NE(multiSgPtr, nullptr);
    ed::SetCurrentEditor(editor.getContext());
    const ImVec2 multiBodyScreen = ed::CanvasToScreen(ImVec2(
        multiSgPtr->position.x + multiSgPtr->size.x * 0.5f,
        multiSgPtr->position.y + multiSgPtr->size.y * 0.5f));
    ed::SetCurrentEditor(nullptr);

    dragMouse(minerPinScreen, multiBodyScreen);

    EXPECT_TRUE(editor.isSubgraphPortChooserOpen());

    // Press Enter in Port Chooser -> connects first unwired inner port (Smelter A)
    io.AddKeyEvent(ImGuiKey_Enter, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);

    EXPECT_FALSE(editor.isSubgraphPortChooserOpen());
    EXPECT_TRUE(graph->connectionExists(minerOut, sMultiAIn));
    EXPECT_FALSE(graph->connectionExists(minerOut, sMultiBIn));

    // 3. ProxyPin -> Empty Canvas with Shift+Drag (1 match -> creates ResourceSink in Root & connects!)
    const uint64_t singleIngotProxyId =
        const_cast<SubgraphHandleTable&>(editor.getSubgraphHandleTable()).internProxyPin(
            ProxyPinHandleKey{sgSingle, /*is_output=*/true, "ingot"});
    const ImVec2 singleOutProxyScreen = getPinScreenCenter(IdUtils::toProxyPinId(singleIngotProxyId));
    ed::SetCurrentEditor(editor.getContext());
    const ImVec2 emptyDropScreen = ed::CanvasToScreen(ImVec2(680.0f, 100.0f));
    ed::SetCurrentEditor(nullptr);

    const size_t nodesBeforeShiftDrag = graph->getNodes().size();
    io.AddKeyEvent(ImGuiMod_Shift, true);
    dragMouse(singleOutProxyScreen, emptyDropScreen);
    io.AddKeyEvent(ImGuiMod_Shift, false);
    renderEditorFrame(editor);

    EXPECT_EQ(graph->getNodes().size(), nodesBeforeShiftDrag + 1u);
    bool foundConnectedExport = false;
    for (const Node& n : graph->getNodes()) {
        if (n.kind == NodeKind::ResourceSink && n.subgraph_id == kRootSubgraphId &&
            !n.input_ports.empty() && graph->connectionExists(sSingleOut, n.input_ports[0])) {
            foundConnectedExport = true;
            break;
        }
    }
    EXPECT_TRUE(foundConnectedExport);
    // ProxyPin Shift+Drag also opens the newly created terminal's rate popover (§5.2); dismiss with Esc
    EXPECT_NE(findOpenPopupWindow(), nullptr);
    io.AddKeyEvent(ImGuiKey_Escape, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    renderEditorFrame(editor);

    // 4. Inside sgMulti: drag from incoming Boundary Portal Pin (Miner) to Smelter B input pin -> connects unambiguously!
    ASSERT_TRUE(editor.setActiveSubgraphId(sgMulti));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(-120.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    const ImVec2 portalPinScreen = getPinScreenCenter(IdUtils::toPortalPinId(minerOut));
    const ImVec2 smelterBInScreen = getPinScreenCenter(IdUtils::toPinId(sMultiBIn));

    dragMouse(portalPinScreen, smelterBInScreen);

    EXPECT_TRUE(graph->connectionExists(minerOut, sMultiBIn));
}

TEST_F(ApplicationLifecycleTest, SubgraphPopovers_ProxyPinOneToOneOneToManyAndBundledLinkContextMenu) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_popovers_test", "name": "Subgraph Popovers Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt",    "name": "Smelt",    "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "sg_popovers.fpp", "SubgraphPopoversTest");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{40.0f, 120.0f}));

    const uint64_t sgOne = graph->addSubgraph("One", kRootSubgraphId, Vec2{320.0f, 60.0f});
    const uint64_t s1 = graph->addNode("Smelter 1", "smelt");
    ASSERT_TRUE(graph->setNodeSubgraph(s1, sgOne));

    const uint64_t sgTwo = graph->addSubgraph("Two", kRootSubgraphId, Vec2{320.0f, 240.0f});
    const uint64_t s2a = graph->addNode("Smelter 2A", "smelt");
    const uint64_t s2b = graph->addNode("Smelter 2B", "smelt");
    ASSERT_TRUE(graph->setNodeSubgraph(s2a, sgTwo));
    ASSERT_TRUE(graph->setNodeSubgraph(s2b, sgTwo));

    const uint64_t minerOut = graph->getNode(minerId)->output_ports[0];
    const uint64_t s1Out = graph->getNode(s1)->output_ports[0];
    const uint64_t s2aIn = graph->getNode(s2a)->input_ports[0];
    const uint64_t s2bIn = graph->getNode(s2b)->input_ports[0];
    ASSERT_NE(graph->addConnection(minerOut, s2aIn), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(minerOut, s2bIn), static_cast<uint64_t>(-1));

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    auto getPinScreenCenter = [&](ed::PinId pid) -> ImVec2 {
        auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor.getContext());
        ed::Detail::Pin* pin = detail ? detail->FindPin(pid) : nullptr;
        if (!pin) return ImVec2(0.0f, 0.0f);
        ed::SetCurrentEditor(editor.getContext());
        const ImVec2 sc = ed::CanvasToScreen(pin->m_Bounds.GetCenter());
        ed::SetCurrentEditor(nullptr);
        return sc;
    };

    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;
    // Focus editor window first
    io.AddMousePosEvent(12.0f, 12.0f);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    // 1. Right-clicking 1:1 Proxy Pin on sgOne (output ingot) opens standard "Pin Context Menu" targeting s1Out!
    const uint64_t oneOutProxyId =
        const_cast<SubgraphHandleTable&>(editor.getSubgraphHandleTable()).internProxyPin(
            ProxyPinHandleKey{sgOne, /*is_output=*/true, "ingot"});
    const ImVec2 oneOutScreen = getPinScreenCenter(IdUtils::toProxyPinId(oneOutProxyId));

    io.AddMousePosEvent(oneOutScreen.x, oneOutScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    ASSERT_NE(findOpenPopupWindow(), nullptr);
    // Render one frame so SetKeyboardFocusHere() activates the MathInput before typing
    renderEditorFrame(editor);
    io.AddInputCharactersUTF8("25");
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Enter, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);

    EXPECT_NEAR(graph->getPort(s1Out)->user_constraint, 25.0, 1e-6);

    // 2. Right-clicking 1:N Proxy Pin on sgTwo (input ore, 2 underlying ports) opens "##ProxyPinPopover"
    const uint64_t twoInProxyId =
        const_cast<SubgraphHandleTable&>(editor.getSubgraphHandleTable()).internProxyPin(
            ProxyPinHandleKey{sgTwo, /*is_output=*/false, "ore"});
    const ImVec2 twoInScreen = getPinScreenCenter(IdUtils::toProxyPinId(twoInProxyId));

    io.AddMousePosEvent(twoInScreen.x, twoInScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    EXPECT_TRUE(editor.isProxyPinPopoverOpen());
    ASSERT_NE(findOpenPopupWindow(), nullptr);

    // Close 1:N popup cleanly with Escape
    io.AddKeyEvent(ImGuiKey_Escape, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    renderEditorFrame(editor);
    EXPECT_FALSE(editor.isProxyPinPopoverOpen());

    // 3. Right-click bundled VisualLink (Miner -> Smelter 2A & 2B) -> Link Context Menu shows per-wire Disconnect!
    const SubgraphCanvasView& view = editor.getCachedCanvasView();
    const VisualLinkView* bundled = nullptr;
    for (const VisualLinkView& vl : view.visual_links) {
        if (vl.is_bundled()) {
            bundled = &vl;
            break;
        }
    }
    ASSERT_NE(bundled, nullptr);
    ASSERT_EQ(bundled->connection_ids.size(), 2u);
    const uint64_t firstConnId = bundled->connection_ids[0];
    const ImVec2 minerOutScreen = getPinScreenCenter(IdUtils::toPinId(minerOut));
    const ImVec2 linkMidScreen((minerOutScreen.x + twoInScreen.x) * 0.5f,
                               (minerOutScreen.y + twoInScreen.y) * 0.5f);

    io.AddMousePosEvent(linkMidScreen.x, linkMidScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    ImGuiWindow* linkMenu = findOpenPopupWindow();
    ASSERT_NE(linkMenu, nullptr);
    const ImGuiID wireScope = ImHashData(&firstConnId, sizeof(int), linkMenu->ID);
    ImGui::ActivateItemByID(ImHashStr("Disconnect", 0, wireScope));
    renderEditorFrame(editor);

    // Exactly 1 of the 2 parallel wires was disconnected; the other remains intact!
    const size_t remainingWires =
        (graph->connectionExists(minerOut, s2aIn) ? 1u : 0u) +
        (graph->connectionExists(minerOut, s2bIn) ? 1u : 0u);
    EXPECT_EQ(remainingWires, 1u);
}

TEST_F(ApplicationLifecycleTest, SubgraphNav_CameraSaveRestoreFirstEntryAutoFitAndProjectIoSync) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_nav_cam_test", "name": "Subgraph Nav Camera Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt",    "name": "Smelt",    "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] }
      ]
    })JSON";
    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));
    const auto sharedGd = FactoryGraph::makeSharedGameData(pkg);

    const fs::path projPath = dirA / "nav_cam_sync.fpp";
    uint64_t sgOuter = 0;
    uint64_t sgEmpty = 0;
    {
        FactoryNodeEditor editor(sharedGd, projPath, "NavCam");
        FactoryGraph* graph = editor.getGraph();
        ASSERT_NE(graph, nullptr);

        const uint64_t minerId = graph->addNode("Miner", "mine_ore");
        ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{100.0f, 100.0f}));
        const uint64_t smelterId = graph->addNode("Smelter", "smelt");
        ASSERT_TRUE(graph->setNodePosition(smelterId, Vec2{600.0f, 350.0f}));
        sgOuter = graph->addSubgraph("Petrochem", kRootSubgraphId, Vec2{320.0f, 120.0f});
        sgEmpty = graph->addSubgraph("EmptyChild", sgOuter, Vec2{900.0f, 350.0f});
        ASSERT_TRUE(graph->setNodeSubgraph(smelterId, sgOuter));
        ASSERT_NE(graph->addConnection(graph->getNode(minerId)->output_ports[0],
                                       graph->getNode(smelterId)->input_ports[0]),
                  static_cast<uint64_t>(-1));
        ASSERT_FALSE(graph->getSubgraph(sgOuter)->camera.initialized);
        ASSERT_FALSE(graph->getSubgraph(sgEmpty)->camera.initialized);

        // Render Root and set a distinct Root camera + selection + flow animation
        renderEditorFrame(editor);
        ed::SetCurrentEditor(editor.getContext());
        ed::SetViewState(ImVec2(150.0f, -90.0f), 1.25f);
        ed::SelectNode(IdUtils::toNodeId(minerId), false);
        ed::SetCurrentEditor(nullptr);
        editor.showFlow();
        renderEditorFrame(editor);
        EXPECT_EQ(editor.getSelectedNodeIds().size(), 1u);

        // 1. First entry into sgOuter: saves Root camera, clears selection/flow, runs first-entry auto-fit!
        const uint64_t scopeBefore = editor.getScopeGen();
        ASSERT_TRUE(editor.enterSubgraph(sgOuter, /*recordHistory=*/true));
        EXPECT_GT(editor.getScopeGen(), scopeBefore);
        EXPECT_EQ(editor.getActiveSubgraphId(), sgOuter);
        EXPECT_TRUE(editor.getSelectedNodeIds().empty());
        EXPECT_EQ(editor.getFlowAnimationUntil(), 0.0);
        EXPECT_TRUE(editor.getRootCamera().initialized);
        EXPECT_NEAR(editor.getRootCamera().scroll.x, 150.0f, 1e-2f);
        EXPECT_NEAR(editor.getRootCamera().scroll.y, -90.0f, 1e-2f);
        EXPECT_NEAR(editor.getRootCamera().zoom, 1.25f, 1e-3f);

        renderEditorFrame(editor);
        // First-entry auto-fit must have marked sgOuter->camera.initialized = true and moved away from Root's camera
        ASSERT_TRUE(graph->getSubgraph(sgOuter)->camera.initialized);
        ImVec2 fittedScroll(0.0f, 0.0f);
        float fittedZoom = 1.0f;
        ed::SetCurrentEditor(editor.getContext());
        ed::GetViewState(&fittedScroll, &fittedZoom);
        ed::SetCurrentEditor(nullptr);
        EXPECT_NEAR(fittedScroll.x, graph->getSubgraph(sgOuter)->camera.scroll.x, 1e-2f);
        EXPECT_NEAR(fittedScroll.y, graph->getSubgraph(sgOuter)->camera.scroll.y, 1e-2f);
        EXPECT_NEAR(fittedZoom, graph->getSubgraph(sgOuter)->camera.zoom, 1e-3f);

        // Set a custom camera inside sgOuter
        ed::SetCurrentEditor(editor.getContext());
        ed::SetViewState(ImVec2(-220.0f, 45.0f), 0.8f);
        ed::SetCurrentEditor(nullptr);
        renderEditorFrame(editor);

        // 2. First entry into empty subgraph sgEmpty: saves sgOuter camera, centers empty canvas at (0,0), 1.0f
        ASSERT_TRUE(editor.enterSubgraph(sgEmpty, /*recordHistory=*/true));
        renderEditorFrame(editor);
        EXPECT_NEAR(graph->getSubgraph(sgOuter)->camera.scroll.x, -220.0f, 1e-2f);
        EXPECT_NEAR(graph->getSubgraph(sgOuter)->camera.scroll.y, 45.0f, 1e-2f);
        EXPECT_NEAR(graph->getSubgraph(sgOuter)->camera.zoom, 0.8f, 1e-3f);

        ASSERT_TRUE(graph->getSubgraph(sgEmpty)->camera.initialized);
        ed::SetCurrentEditor(editor.getContext());
        ImVec2 emptyScroll(99.0f, 99.0f);
        float emptyZoom = 99.0f;
        ed::GetViewState(&emptyScroll, &emptyZoom);
        EXPECT_NEAR(emptyScroll.x, 0.0f, 1e-2f);
        EXPECT_NEAR(emptyScroll.y, 0.0f, 1e-2f);
        EXPECT_NEAR(emptyZoom, 1.0f, 1e-3f);

        // Pan inside sgEmpty and save WHILE INSIDE sgEmpty!
        ed::SetViewState(ImVec2(33.0f, 44.0f), 0.6f);
        ed::SetCurrentEditor(nullptr);
        renderEditorFrame(editor);
        ASSERT_TRUE(editor.save());
    }

    // 3. Verify saved .fpp JSON has Root's camera in top-level "camera" and sgEmpty's active_subgraph_id + camera!
    {
        std::ifstream ifs(projPath);
        ASSERT_TRUE(ifs.good());
        nlohmann::json j;
        ifs >> j;
        ASSERT_TRUE(j.contains("camera") && j["camera"].is_object());
        EXPECT_NEAR(j["camera"]["scroll"][0].get<float>(), 150.0f, 1e-2f);
        EXPECT_NEAR(j["camera"]["scroll"][1].get<float>(), -90.0f, 1e-2f);
        EXPECT_NEAR(j["camera"]["zoom"].get<float>(), 1.25f, 1e-3f);
        EXPECT_EQ(j["graph_data"]["active_subgraph_id"].get<uint64_t>(), sgEmpty);
    }

    // 4. Reopen project in a fresh editor: restores sgEmpty + its camera, and stepping out restores sgOuter + Root!
    {
        FactoryNodeEditor reopened(sharedGd, projPath, "NavCamReopen");
        ASSERT_TRUE(reopened.isLoadedSuccessfully());
        EXPECT_EQ(reopened.getActiveSubgraphId(), sgEmpty);
        EXPECT_TRUE(reopened.getRootCamera().initialized);
        EXPECT_NEAR(reopened.getRootCamera().scroll.x, 150.0f, 1e-2f);
        EXPECT_NEAR(reopened.getRootCamera().scroll.y, -90.0f, 1e-2f);
        EXPECT_NEAR(reopened.getRootCamera().zoom, 1.25f, 1e-3f);

        ImVec2 sc(0.0f, 0.0f);
        float zm = 1.0f;
        ed::SetCurrentEditor(reopened.getContext());
        ed::GetViewState(&sc, &zm);
        ed::SetCurrentEditor(nullptr);
        EXPECT_NEAR(sc.x, 33.0f, 1e-2f);
        EXPECT_NEAR(sc.y, 44.0f, 1e-2f);
        EXPECT_NEAR(zm, 0.6f, 1e-3f);

        ASSERT_TRUE(reopened.stepOutToParent());
        EXPECT_EQ(reopened.getActiveSubgraphId(), sgOuter);
        ed::SetCurrentEditor(reopened.getContext());
        ed::GetViewState(&sc, &zm);
        ed::SetCurrentEditor(nullptr);
        EXPECT_NEAR(sc.x, -220.0f, 1e-2f);
        EXPECT_NEAR(sc.y, 45.0f, 1e-2f);
        EXPECT_NEAR(zm, 0.8f, 1e-3f);

        ASSERT_TRUE(reopened.stepOutToParent());
        EXPECT_EQ(reopened.getActiveSubgraphId(), kRootSubgraphId);
        ed::SetCurrentEditor(reopened.getContext());
        ed::GetViewState(&sc, &zm);
        ed::SetCurrentEditor(nullptr);
        EXPECT_NEAR(sc.x, 150.0f, 1e-2f);
        EXPECT_NEAR(sc.y, -90.0f, 1e-2f);
        EXPECT_NEAR(zm, 1.25f, 1e-3f);
    }
}

TEST_F(ApplicationLifecycleTest, SubgraphNav_DoubleClickCardsPortalsAndKeyboardMouseHistoryShortcuts) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_nav_keys_test", "name": "Subgraph Nav Keys Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt",    "name": "Smelt",    "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] }
      ]
    })JSON";
    const fs::path gdDir = dirA / "gd_nav_keys";
    fs::create_directories(gdDir);
    const fs::path gdPath = gdDir / "game.json";
    {
        std::ofstream ofs(gdPath);
        ofs << manifest;
    }

    AppSettings savedSettings = SettingsManager::instance().getSettings();
    AppSettings testSettings = savedSettings;
    testSettings.snapToGrid = false;
    testSettings.snapModifierMode = SnapModifierMode::TapToggle;
    SettingsManager::instance().setSettings(testSettings);

    Application app;
    const fs::path projFile = dirA / "nav_keys.fpp";
    app.createNewEditor(gdPath, projFile, "NavKeys", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{60.0f, 140.0f}));
    const uint64_t smelterId = graph->addNode("Smelter", "smelt");
    ASSERT_TRUE(graph->setNodePosition(smelterId, Vec2{280.0f, 140.0f}));
    const uint64_t sgA = graph->addSubgraph("Smelting", kRootSubgraphId, Vec2{380.0f, 140.0f});
    ASSERT_TRUE(graph->setNodeSubgraph(smelterId, sgA));
    ASSERT_TRUE(graph->setSubgraphCamera(sgA, SubgraphCamera{Vec2{-160.0f, 0.0f}, 1.0f, true}));
    const uint64_t minerOut = graph->getNode(minerId)->output_ports[0];
    const uint64_t smelterIn = graph->getNode(smelterId)->input_ports[0];
    ASSERT_NE(graph->addConnection(minerOut, smelterIn), static_cast<uint64_t>(-1));

    auto renderApp = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    auto getNodeScreenCenter = [&](ed::NodeId nid) -> ImVec2 {
        auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor->getContext());
        ed::Detail::Node* n = detail ? detail->FindNode(nid) : nullptr;
        if (!n) return ImVec2(0.0f, 0.0f);
        ed::SetCurrentEditor(editor->getContext());
        const ImVec2 sc = ed::CanvasToScreen(n->m_Bounds.GetCenter());
        ed::SetCurrentEditor(nullptr);
        return sc;
    };

    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;
    ed::SetCurrentEditor(editor->getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderApp();
    renderApp();

    // Focus canvas window
    const ImVec2 sgCardCenter = getNodeScreenCenter(IdUtils::toSubgraphNodeId(sgA));
    ASSERT_GT(sgCardCenter.x, 1.0f);
    ASSERT_GT(sgCardCenter.y, 1.0f);

    // 1. Double-click Subgraph Card -> steps into sgA!
    io.AddMousePosEvent(sgCardCenter.x, sgCardCenter.y);
    renderApp();
    io.AddMouseButtonEvent(0, true);
    renderApp();
    io.AddMouseButtonEvent(0, false);
    renderApp();
    io.AddMouseButtonEvent(0, true);
    renderApp();
    io.AddMouseButtonEvent(0, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);

    // 2. Inside sgA: Double-click incoming Boundary Portal Card -> jumps to Miner on Root and selects it!
    renderApp();
    const ImVec2 portalCenter = getNodeScreenCenter(IdUtils::toPortalNodeId(minerOut));
    ASSERT_GT(portalCenter.x, 1.0f);
    io.AddMousePosEvent(portalCenter.x, portalCenter.y);
    renderApp();
    io.AddMouseButtonEvent(0, true);
    renderApp();
    io.AddMouseButtonEvent(0, false);
    renderApp();
    io.AddMouseButtonEvent(0, true);
    renderApp();
    io.AddMouseButtonEvent(0, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_EQ(editor->getSelectedNodeIds(), std::vector<uint64_t>{minerId});

    // 3. Hover priority for E: Miner is selected, mouse hovers sgA card -> pressing E steps into sgA!
    renderApp();
    const ImVec2 sgCenter2 = getNodeScreenCenter(IdUtils::toSubgraphNodeId(sgA));
    io.AddMousePosEvent(sgCenter2.x, sgCenter2.y);
    renderApp();
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_E, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_E, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);

    // 4. Inside sgA: hover Portal Card + E -> jumps to Miner on Root!
    renderApp();
    const ImVec2 portalCenter2 = getNodeScreenCenter(IdUtils::toPortalNodeId(minerOut));
    io.AddMousePosEvent(portalCenter2.x, portalCenter2.y);
    renderApp();
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_E, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_E, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_EQ(editor->getSelectedNodeIds(), std::vector<uint64_t>{minerId});

    // 5. Select single Subgraph Card + Enter -> steps into sgA!
    io.AddMousePosEvent(10.0f, 10.0f); // Move cursor off any card
    renderApp();
    ed::SetCurrentEditor(editor->getContext());
    ed::SelectNode(IdUtils::toSubgraphNodeId(sgA), /*append=*/false);
    ed::SetCurrentEditor(nullptr);
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_Enter, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);

    // 6. Step Out via Q, then re-enter, Step Out via Backspace, re-enter, Step Out via Alt+Up (no snap toggle!)
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_Q, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_Q, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);

    ASSERT_TRUE(editor->enterSubgraph(sgA, true));
    renderApp();
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_Backspace, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_Backspace, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);

    ASSERT_TRUE(editor->enterSubgraph(sgA, true));
    renderApp();
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiMod_Alt, true);
    io.AddKeyEvent(ImGuiKey_LeftAlt, true);
    io.AddKeyEvent(ImGuiKey_UpArrow, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_UpArrow, false);
    io.AddKeyEvent(ImGuiKey_LeftAlt, false);
    io.AddKeyEvent(ImGuiMod_Alt, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_FALSE(SettingsManager::instance().getSettings().snapToGrid);

    // 7. Browser-style Back/Forward via Mouse4/Mouse5 and Alt+Left/Alt+Right (even when canvas NOT focused!)
    // Current history ends with [..., sgA, Root]; Back goes to sgA, Forward returns to Root.
    setEditorFocused(*editor, false);
    io.AddMouseButtonEvent(3, true);
    renderApp();
    io.AddMouseButtonEvent(3, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);

    io.AddMouseButtonEvent(4, true);
    renderApp();
    io.AddMouseButtonEvent(4, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);

    io.AddKeyEvent(ImGuiMod_Alt, true);
    io.AddKeyEvent(ImGuiKey_LeftAlt, true);
    io.AddKeyEvent(ImGuiKey_LeftArrow, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_LeftArrow, false);
    io.AddKeyEvent(ImGuiKey_LeftAlt, false);
    io.AddKeyEvent(ImGuiMod_Alt, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);
    EXPECT_FALSE(SettingsManager::instance().getSettings().snapToGrid);

    io.AddKeyEvent(ImGuiMod_Alt, true);
    io.AddKeyEvent(ImGuiKey_LeftAlt, true);
    io.AddKeyEvent(ImGuiKey_RightArrow, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_RightArrow, false);
    io.AddKeyEvent(ImGuiKey_LeftAlt, false);
    io.AddKeyEvent(ImGuiMod_Alt, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_FALSE(SettingsManager::instance().getSettings().snapToGrid);

    // 8. WantTextInput suppresses Q / Backspace / Alt+Left
    ASSERT_TRUE(editor->enterSubgraph(sgA, true));
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_Q, true);
    ImGui::NewFrame();
    io.WantTextInput = true;
    handleApplicationShortcuts(app);
    ImGui::EndFrame();
    io.AddKeyEvent(ImGuiKey_Q, false);
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);

    SettingsManager::instance().setSettings(savedSettings);
}

TEST_F(ApplicationLifecycleTest, SubgraphNav_SilentCrossScopeUndoRedoAndNearestAncestorFallback) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_nav_undo_test", "name": "Subgraph Nav Undo Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [ { "id": "ore", "name": "Iron Ore" } ],
      "machines":  [ { "id": "miner", "name": "Miner" } ],
      "recipes":   [ { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
                       "in": [], "out": [["ore", 10.0]] } ]
    })JSON";
    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "nav_undo.fpp", "NavUndo");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    // Build Root -> sgA -> sgB -> sgC
    const uint64_t sgA = graph->addSubgraph("A", kRootSubgraphId);
    const uint64_t sgB = graph->addSubgraph("B", sgA);
    const uint64_t sgC = graph->addSubgraph("C", sgB);
    renderEditorFrame(editor);

    // Visit A and save distinct camera, then visit B and save distinct camera, then C
    ASSERT_TRUE(editor.enterSubgraph(sgA, true));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(111.0f, 222.0f), 0.75f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);

    ASSERT_TRUE(editor.enterSubgraph(sgB, true));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(333.0f, 444.0f), 1.5f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);

    ASSERT_TRUE(editor.enterSubgraph(sgC, true));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(555.0f, 666.0f), 0.5f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);

    // 1. Silent cross-scope Undo/Redo (S14): add a node inside sgC, step out to sgA, undo -> stays in sgA!
    editor.executeCommand(std::make_unique<AddNodeCommand>(
        "InnerMiner", "mine_ore", static_cast<uint64_t>(-1), Vec2{0.0f, 0.0f}, "miner", sgC));
    ASSERT_EQ(graph->getNodes().size(), 1u);
    ASSERT_TRUE(editor.enterSubgraph(sgA, true));
    editor.undo();
    EXPECT_EQ(graph->getNodes().size(), 0u);
    EXPECT_EQ(editor.getActiveSubgraphId(), sgA); // Stayed silently in sgA!
    editor.redo();
    EXPECT_EQ(graph->getNodes().size(), 1u);
    EXPECT_EQ(editor.getActiveSubgraphId(), sgA); // Stayed silently in sgA!

    // 2. Undo deletes currently active subgraph sgD -> falls back silently to parent sgC and restores sgC's camera!
    ASSERT_TRUE(editor.enterSubgraph(sgC, true));
    const uint64_t sgD = editor.createEmptySubgraphAt(Vec2{50.0f, 50.0f});
    ASSERT_NE(sgD, kRootSubgraphId);
    ASSERT_TRUE(editor.enterSubgraph(sgD, true));
    EXPECT_EQ(editor.getActiveSubgraphId(), sgD);

    editor.undo(); // Removes sgD while we are inside sgD!
    EXPECT_EQ(graph->getSubgraph(sgD), nullptr);
    EXPECT_EQ(editor.getActiveSubgraphId(), sgC);
    ImVec2 sc(0.0f, 0.0f);
    float zm = 1.0f;
    ed::SetCurrentEditor(editor.getContext());
    ed::GetViewState(&sc, &zm);
    ed::SetCurrentEditor(nullptr);
    EXPECT_NEAR(sc.x, 555.0f, 1e-2f);
    EXPECT_NEAR(sc.y, 666.0f, 1e-2f);
    EXPECT_NEAR(zm, 0.5f, 1e-3f);

    // 3. Multi-level ancestor deletion: delete sgB (which contains sgC), undo to restore, enter sgC,
    //    then redo deletion -> falls back to nearest surviving ancestor sgA and restores sgA's camera!
    ASSERT_TRUE(editor.enterSubgraph(sgA, true));
    editor.executeCommand(std::make_unique<DeleteSubgraphCommand>(sgB));
    ASSERT_EQ(graph->getSubgraph(sgB), nullptr);
    ASSERT_EQ(graph->getSubgraph(sgC), nullptr);
    editor.undo();
    ASSERT_NE(graph->getSubgraph(sgB), nullptr);
    ASSERT_NE(graph->getSubgraph(sgC), nullptr);

    ASSERT_TRUE(editor.enterSubgraph(sgC, true));
    ASSERT_EQ(editor.getActiveSubgraphId(), sgC);
    editor.redo(); // Deletes sgB AND sgC while inside sgC!
    EXPECT_EQ(graph->getSubgraph(sgC), nullptr);
    EXPECT_EQ(graph->getSubgraph(sgB), nullptr);
    EXPECT_EQ(editor.getActiveSubgraphId(), sgA);
    ed::SetCurrentEditor(editor.getContext());
    ed::GetViewState(&sc, &zm);
    ed::SetCurrentEditor(nullptr);
    EXPECT_NEAR(sc.x, 111.0f, 1e-2f);
    EXPECT_NEAR(sc.y, 222.0f, 1e-2f);
    EXPECT_NEAR(zm, 0.75f, 1e-3f);

    // History navigation skips deleted sgB/sgC cleanly
    EXPECT_TRUE(editor.canNavigateBack());
    EXPECT_TRUE(editor.navigateBack());
    EXPECT_EQ(editor.getActiveSubgraphId(), kRootSubgraphId);
}

TEST_F(ApplicationLifecycleTest, SubgraphNav_StatusBarBreadcrumbsOverflowDropdownAndMutedPill) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_nav_bc_test", "name": "BC" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [ { "id": "ore", "name": "Iron Ore" } ],
      "machines":  [ { "id": "miner", "name": "Miner" } ],
      "recipes":   [ { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
                       "in": [], "out": [["ore", 10.0]] } ]
    })JSON";
    const fs::path gdDir = dirA / "gd_nav_bc";
    fs::create_directories(gdDir);
    const fs::path gdPath = gdDir / "game.json";
    {
        std::ofstream ofs(gdPath);
        ofs << manifest;
    }

    Application app;
    app.createNewEditor(gdPath, dirA / "nav_bc.fpp", "NavBC", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t l1 = graph->addSubgraph("PetrochemicalPlant", kRootSubgraphId);
    const uint64_t l2 = graph->addSubgraph("NaphthaCrackingUnit", l1);
    const uint64_t l3 = graph->addSubgraph("EthyleneDistillation", l2);
    const uint64_t l4 = graph->addSubgraph("PolyethyleneReactor", l3);
    ASSERT_TRUE(graph->setSubgraphMuted(l2, true)); // l4 inherits mute from l2!

    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 origDisplaySize = io.DisplaySize;
    auto renderApp = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    // 1. Wide window: all segments rendered, clicking ancestor l1 jumps directly to l1!
    io.DisplaySize = ImVec2(1920.0f, 900.0f);
    ASSERT_TRUE(editor->enterSubgraph(l4, true));
    renderApp();
    renderApp();

    ImGuiWindow* sbWin = ImGui::FindWindowByName("##WorkbenchStatusBar");
    ASSERT_NE(sbWin, nullptr);
    EXPECT_TRUE(graph->isSubgraphEffectivelyMuted(l4));

    const std::string l1BtnId = "##sb_bc_" + std::to_string(l1);
    ImGui::ActivateItemByID(ImHashStr(l1BtnId.c_str(), 0, sbWin->ID));
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), l1);

    // 2. Narrow window inside l4: middle ancestors collapse into "##sb_bc_ellipsis" dropdown -> clicking l2 jumps to l2!
    ASSERT_TRUE(editor->enterSubgraph(l4, true));
    io.DisplaySize = ImVec2(980.0f, 700.0f);
    renderApp();
    renderApp();

    sbWin = ImGui::FindWindowByName("##WorkbenchStatusBar");
    ASSERT_NE(sbWin, nullptr);
    ImGui::ActivateItemByID(ImHashStr("##sb_bc_ellipsis", 0, sbWin->ID));
    renderApp();
    renderApp();

    ImGuiWindow* overflowPopup = findOpenPopupWindow();
    ASSERT_NE(overflowPopup, nullptr);
    const ImGuiID l2Scope = ImHashData(&l2, sizeof(int), overflowPopup->ID);
    ImGui::ActivateItemByID(ImHashStr("NaphthaCrackingUnit", 0, l2Scope));
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), l2);

    // 3. Click Root breadcrumb -> returns to Root
    sbWin = ImGui::FindWindowByName("##WorkbenchStatusBar");
    ASSERT_NE(sbWin, nullptr);
    ImGui::ActivateItemByID(ImHashStr("##sb_bc_0", 0, sbWin->ID));
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);

    io.DisplaySize = origDisplaySize;
}

TEST_F(ApplicationLifecycleTest, SubgraphWorkbench_InspectorTotalsExplorerProblemsAndRename) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_wb_test", "name": "Subgraph WB" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "option_sets": {
        "tiers": {
          "options": [
            { "key": "lv", "label": "LV" },
            { "key": "hv", "label": "HV" }
          ]
        }
      },
      "parameters": {
        "tier": { "type": "enum", "label": "Tier", "option_set": "tiers", "default": "lv" }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "display": ["totals", "body"] }
      },
      "profiles": {
        "tiered": {
          "params": ["tier"],
          "metrics": { "power": { "value": "node.machines * 10.0" } }
        }
      },
      "machines": [
        { "id": "miner",   "name": "Miner",   "profile": "tiered" },
        { "id": "smelter", "name": "Smelter", "profile": "tiered" },
        { "id": "press",   "name": "Press",   "profile": "tiered" }
      ],
      "recipes": [
        { "id": "mine_ore",    "name": "Mine Ore",    "time": 1.0, "machines": ["miner"],   "in": [],               "out": [["ore", 2.0]] },
        { "id": "smelt_ingot", "name": "Smelt Ingot", "time": 1.0, "machines": ["smelter"], "in": [["ore", 1.0]],   "out": [["ingot", 1.0]] },
        { "id": "make_plate",  "name": "Make Plate",  "time": 1.0, "machines": ["press"],   "in": [["ingot", 2.0]], "out": [["plate", 1.0]] }
      ]
    })JSON";
    const fs::path gdDir = dirA / "gd_sg_wb";
    fs::create_directories(gdDir);
    const fs::path gdPath = gdDir / "game.json";
    {
        std::ofstream ofs(gdPath);
        ofs << manifest;
    }

    Application app;
    app.setInspectorOpen(true);
    app.setTotalsOpen(true);
    app.setExplorerOpen(true);
    app.setProblemsOpen(true);
    app.createNewEditor(gdPath, dirA / "sg_wb.fpp", "SubgraphWB", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);

    // Root Miner (capped 2 ore/s) -> Subgraph Petrochem { Smelter -> Subgraph Poly { Plate Press (target 10 plate/s -> bottlenecked!) } }
    // Plus an empty subgraph EmptyBox.
    const uint64_t nMine = graph->addNode("Root Miner", "mine_ore");
    const uint64_t nSmelt = graph->addNode("Inner Smelter", "smelt_ingot");
    const uint64_t nPress = graph->addNode("Deep Press", "make_plate");
    const uint64_t sgOuter = graph->addSubgraph("Petrochem", kRootSubgraphId, Vec2{300.0f, 0.0f});
    const uint64_t sgInner = graph->addSubgraph("Polyethylene", sgOuter, Vec2{250.0f, 0.0f});
    const uint64_t sgEmpty = graph->addSubgraph("EmptyBox", kRootSubgraphId, Vec2{600.0f, 0.0f});

    ASSERT_TRUE(graph->setNodeSubgraph(nSmelt, sgOuter));
    ASSERT_TRUE(graph->setNodeSubgraph(nPress, sgInner));

    const uint64_t pMineOut = graph->getNode(nMine)->output_ports[0];
    const uint64_t pSmeltIn = graph->getNode(nSmelt)->input_ports[0];
    const uint64_t pSmeltOut = graph->getNode(nSmelt)->output_ports[0];
    const uint64_t pPressIn = graph->getNode(nPress)->input_ports[0];
    const uint64_t pPressOut = graph->getNode(nPress)->output_ports[0];

    ASSERT_NE(graph->addConnection(pMineOut, pSmeltIn), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(pSmeltOut, pPressIn), static_cast<uint64_t>(-1));
    ASSERT_TRUE(graph->setPortConstraint(pMineOut, 2.0, ConstraintMode::LIMIT));
    ASSERT_TRUE(graph->setPortConstraint(pPressOut, 10.0, ConstraintMode::TARGET));
    editorRunSolve(*editor);

    auto renderApp = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    // 1. Select single Subgraph Card -> Inspector renders Subgraph Inspector + recursive Selection Totals!
    editorSelectCanvasItems(*editor, {}, {sgOuter}, /*append=*/false);
    editor->setTotalsScope(TotalsScope::Selection);
    renderApp();
    renderApp();

    const ScopedTotalsResult& selTotals = editor->getCachedTotals();
    EXPECT_EQ(selTotals.scope, TotalsScope::Selection);
    EXPECT_EQ(selTotals.scoped_node_count, 2u); // nSmelt + nPress expanded recursively!

    // Inner Nodes Bulk Edit cache covers both recursive recipe nodes (nSmelt & nPress)
    const SharedInspectorData& innerBulk = editorGetSubgraphInnerBulk(*editor, sgOuter);
    EXPECT_EQ(innerBulk.valid_node_ids.size(), 2u);
    auto bulkTierCmd = buildBulkChangeParamCommand(
        *graph, innerBulk.valid_node_ids,
        "tier", gamedata::ParamValue::string("hv"));
    ASSERT_NE(bulkTierCmd, nullptr);
    editor->executeCommand(std::move(bulkTierCmd));
    EXPECT_EQ(graph->getNodeParam(nSmelt, "tier")->asString(), "hv");
    EXPECT_EQ(graph->getNodeParam(nPress, "tier")->asString(), "hv");
    EXPECT_EQ(graph->getNodeParam(nMine, "tier")->asString(), "lv"); // Root miner untouched!
    editor->undo();
    EXPECT_EQ(graph->getNodeParam(nSmelt, "tier")->asString(), "lv");
    EXPECT_EQ(graph->getNodeParam(nPress, "tier")->asString(), "lv");

    // 2. Multi-select mixed Subgraph Card + Root Node -> expands all 3 nodes into BulkEdit & Selection Totals!
    editorSelectCanvasItems(*editor, {nMine}, {sgOuter}, /*append=*/false);
    renderApp();
    EXPECT_EQ(editorGetSharedInspector(*editor).valid_node_ids.size(), 3u);
    EXPECT_EQ(editor->getCachedTotals().scoped_node_count, 3u);

    // 3. TotalsScope::Subgraph inside populated sgOuter vs empty sgEmpty
    editor->setTotalsScope(TotalsScope::Subgraph);
    ASSERT_TRUE(editor->enterSubgraph(sgOuter, true));
    renderApp();
    const size_t recomputesAtOuter = editor->getTotalsRecomputeCount();
    EXPECT_EQ(editor->getCachedTotals().scoped_node_count, 2u); // nSmelt + nPress

    ASSERT_TRUE(editor->enterSubgraph(sgInner, true));
    renderApp();
    EXPECT_GT(editor->getTotalsRecomputeCount(), recomputesAtOuter);
    EXPECT_EQ(editor->getCachedTotals().scoped_node_count, 1u); // nPress only

    ASSERT_TRUE(editor->enterSubgraph(sgEmpty, true));
    renderApp();
    EXPECT_EQ(editor->getCachedTotals().scoped_node_count, 0u); // Empty subgraph -> 0, NOT Project!

    // 4. Inside sgOuter: select Boundary Portal -> Portal Inspector renders cleanly;
    //    mute sgOuter & select nSmelt -> parent-muted banner renders cleanly!
    ASSERT_TRUE(editor->enterSubgraph(sgOuter, true));
    renderApp();
    {
        ed::SetCurrentEditor(editor->getContext());
        ed::ClearSelection();
        ed::SelectNode(IdUtils::toPortalNodeId(pMineOut), false);
        editorSyncSelection(*editor);
        ed::SetCurrentEditor(nullptr);
    }
    EXPECT_EQ(editor->getSelectedPortalIds(), (std::vector<uint64_t>{pMineOut}));
    renderApp();

    ASSERT_TRUE(graph->setSubgraphMuted(sgOuter, true));
    editorSelectCanvasItems(*editor, {nSmelt}, {}, /*append=*/false);
    renderApp();
    ASSERT_TRUE(graph->setSubgraphMuted(sgOuter, false));
    editorRunSolve(*editor);

    // 5. Hierarchical Graph Explorer tree & focusSubgraph cross-scope jump
    const ExplorerTree& tree = editor->getCachedExplorerTree();
    EXPECT_EQ(tree.root.total_node_count, 3u);
    EXPECT_EQ(tree.root.child_subgraphs.size(), 2u); // EmptyBox, Petrochem
    editor->focusSubgraph(sgInner, /*zoomToFit=*/false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgOuter);
    EXPECT_EQ(editor->getSelectedSubgraphIds(), (std::vector<uint64_t>{sgInner}));

    // 6. Problems panel subgraph_path & cross-scope Go to Cause jump
    const auto& problems = editor->getCachedProblems();
    uint64_t causeNodeId = static_cast<uint64_t>(-1);
    bool foundInnerBn = false;
    for (const auto& p : problems) {
        if (p.severity == ProblemSeverity::Bottleneck && p.node_id == nPress) {
            foundInnerBn = true;
            EXPECT_EQ(p.subgraph_id, sgInner);
            EXPECT_EQ(p.subgraph_path, "Petrochem / Polyethylene");
            ASSERT_FALSE(p.causes.empty());
            causeNodeId = p.causes[0].node_id;
        }
    }
    ASSERT_TRUE(foundInnerBn);
    EXPECT_EQ(causeNodeId, nMine);
    ASSERT_TRUE(editor->enterSubgraph(sgInner, true));
    editor->focusNode(causeNodeId, /*zoomToFit=*/false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_EQ(editor->getSelectedNodeIds(), (std::vector<uint64_t>{nMine}));

    // 7. Rename Subgraph Popup & Help -> Keyboard Shortcuts modal smoke checks
    editor->openRenameSubgraphPopup(sgOuter);
    renderApp();
    EXPECT_TRUE(editor->isRenameSubgraphPopupOpen());
    app.setShortcutsModalOpen(true);
    renderApp();
    EXPECT_TRUE(app.isShortcutsModalOpen());
    app.setShortcutsModalOpen(false);
}

TEST_F(ApplicationLifecycleTest, SubgraphWorkbench_RecursiveClipboardCopyCutPasteAndDuplicate) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_clip_test", "name": "Subgraph Clip" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" },
        { "id": "press",   "name": "Press" }
      ],
      "recipes": [
        { "id": "mine_ore",    "name": "Mine Ore",    "time": 1.0, "machines": ["miner"],   "in": [],               "out": [["ore", 2.0]] },
        { "id": "smelt_ingot", "name": "Smelt Ingot", "time": 1.0, "machines": ["smelter"], "in": [["ore", 1.0]],   "out": [["ingot", 1.0]] },
        { "id": "make_plate",  "name": "Make Plate",  "time": 1.0, "machines": ["press"],   "in": [["ingot", 2.0]], "out": [["plate", 1.0]] }
      ]
    })JSON";
    const fs::path gdDir = dirA / "gd_sg_clip";
    fs::create_directories(gdDir);
    const fs::path gdPath = gdDir / "game.json";
    {
        std::ofstream ofs(gdPath);
        ofs << manifest;
    }

    Application app;
    app.createNewEditor(gdPath, dirA / "sg_clip.fpp", "SubgraphClip", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor& editor = *app.getEditor(0);
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    // Root Miner -> Outer { Smelter -> Inner { Plate Press } }, with crossing waypoint inside Outer + Empty Subgraph
    const uint64_t nMine = graph->addNode("Miner", "mine_ore");
    const uint64_t nSmelt = graph->addNode("Smelter", "smelt_ingot");
    const uint64_t nPress = graph->addNode("Press", "make_plate");
    const uint64_t sgOuter = graph->addSubgraph("Outer", kRootSubgraphId, Vec2{200.0f, 100.0f});
    const uint64_t sgInner = graph->addSubgraph("Inner", sgOuter, Vec2{180.0f, 40.0f});
    const uint64_t sgEmpty = graph->addSubgraph("EmptyTarget", kRootSubgraphId, Vec2{600.0f, 100.0f});

    ASSERT_TRUE(graph->setSubgraphAccentColor(sgOuter, "purple"));
    ASSERT_TRUE(graph->setSubgraphIcon(sgOuter, SubgraphIconSpec{SubgraphIconKind::Resource, "plate"}));
    ASSERT_TRUE(graph->setNodeSubgraph(nSmelt, sgOuter));
    ASSERT_TRUE(graph->setNodeSubgraph(nPress, sgInner));

    const uint64_t pMineOut = graph->getNode(nMine)->output_ports[0];
    const uint64_t pSmeltIn = graph->getNode(nSmelt)->input_ports[0];
    const uint64_t pSmeltOut = graph->getNode(nSmelt)->output_ports[0];
    const uint64_t pPressIn = graph->getNode(nPress)->input_ports[0];
    ASSERT_NE(graph->addConnection(pMineOut, pSmeltIn), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(pSmeltOut, pPressIn), static_cast<uint64_t>(-1));

    CrossingWaypointKey cwKey;
    cwKey.canvas_subgraph_id = sgOuter;
    cwKey.from = VisualEndpointKey{VisualEndpointKind::RealPort, pSmeltOut, "", true};
    cwKey.to = VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgInner, "ingot", false};
    graph->setCrossingWaypoints(cwKey, CrossingWaypointData{{Vec2{90.0f, 35.0f}}, std::nullopt});

    // 1. Copy sgOuter -> populates nested subgraphs, nodes, internal wire, and crossing waypoint
    editorSelectCanvasItems(editor, {}, {sgOuter}, /*append=*/false);
    CopyBuffer buf;
    editor.copy(buf);
    EXPECT_EQ(buf.subgraphs.size(), 2u);
    EXPECT_EQ(buf.rootCopiedSubgraphIds, (std::unordered_set<uint64_t>{sgOuter}));
    EXPECT_EQ(buf.nodes.size(), 2u);
    EXPECT_EQ(buf.crossingWaypoints.size(), 1u);

    // 2. Paste into sgEmpty (non-Root target!) -> creates cloned Outer + Inner inside sgEmpty!
    ASSERT_TRUE(editor.enterSubgraph(sgEmpty, false));
    editor.paste(buf, /*mapExternalConnections=*/false);
    EXPECT_EQ(graph->getSubgraphs().size(), 5u);
    EXPECT_EQ(graph->getNodes().size(), 5u);
    EXPECT_EQ(graph->getDirectChildSubgraphs(sgEmpty).size(), 1u);
    const uint64_t pastedOuterId = graph->getDirectChildSubgraphs(sgEmpty)[0];
    const Subgraph* pastedOuter = graph->getSubgraph(pastedOuterId);
    ASSERT_NE(pastedOuter, nullptr);
    EXPECT_EQ(pastedOuter->accent_color, "purple");
    EXPECT_EQ(pastedOuter->icon, (SubgraphIconSpec{SubgraphIconKind::Resource, "plate"}));
    EXPECT_EQ(graph->getDirectChildSubgraphs(pastedOuterId).size(), 1u);
    EXPECT_EQ(graph->collectSubgraphDescendantNodes(pastedOuterId).size(), 2u);
    EXPECT_EQ(graph->getAllCrossingWaypoints().size(), 2u); // Original + remapped clone!

    // Undo removes the pasted subtree cleanly
    editor.undo();
    EXPECT_EQ(graph->getSubgraphs().size(), 3u);
    EXPECT_EQ(graph->getNodes().size(), 3u);

    // 3. Paste Special (Ctrl+Shift+V) at Root preserves external connection from Root Miner!
    ASSERT_TRUE(editor.enterSubgraph(kRootSubgraphId, false));
    const size_t connsBeforeSpecial = graph->getConnections().size();
    editor.paste(buf, /*mapExternalConnections=*/true);
    // 1 internal (smelter->press) + 1 mapped external (root miner -> pasted smelter) = +2 connections!
    EXPECT_EQ(graph->getConnections().size(), connsBeforeSpecial + 2u);
    editor.undo();
    EXPECT_EQ(graph->getConnections().size(), connsBeforeSpecial);

    // 4. Duplicate selected Subgraph Card (internal connections only, +32 offset)
    editorSelectCanvasItems(editor, {}, {sgOuter}, /*append=*/false);
    editor.duplicateSelection();
    EXPECT_EQ(graph->getSubgraphs().size(), 5u);
    EXPECT_EQ(graph->getConnections().size(), connsBeforeSpecial + 1u); // Only internal wire duplicated
    editor.undo();
    EXPECT_EQ(graph->getSubgraphs().size(), 3u);

    // 5. Copy & Paste an empty subgraph succeeds (not rejected because nodes.empty())
    editorSelectCanvasItems(editor, {}, {sgEmpty}, /*append=*/false);
    CopyBuffer emptyBuf;
    editor.copy(emptyBuf);
    EXPECT_EQ(emptyBuf.subgraphs.size(), 1u);
    EXPECT_TRUE(emptyBuf.nodes.empty());
    editor.paste(emptyBuf, /*mapExternalConnections=*/false);
    EXPECT_EQ(graph->getSubgraphs().size(), 4u);
    editor.undo();
    EXPECT_EQ(graph->getSubgraphs().size(), 3u);

    // 6. Cut mixed Root Node + Subgraph Card -> single undoable command deletes both & restores cleanly
    editorSelectCanvasItems(editor, {nMine}, {sgOuter}, /*append=*/false);
    CopyBuffer cutBuf;
    editor.cut(cutBuf);
    EXPECT_EQ(graph->getNodes().size(), 0u);
    EXPECT_EQ(graph->getSubgraphs().size(), 1u); // Only sgEmpty survives
    editor.undo();
    EXPECT_EQ(graph->getNodes().size(), 3u);
    EXPECT_EQ(graph->getSubgraphs().size(), 3u);
    EXPECT_EQ(graph->getConnections().size(), connsBeforeSpecial);
}

TEST_F(ApplicationLifecycleTest, SubgraphWorkbench_VirtualTerminalStubsPromoteUnplugAndDetach) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_stub_ui_test", "name": "Stub UI" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],   "in": [],             "out": [["ore", 2.0]] },
        { "id": "smelt",    "name": "Smelt",    "time": 1.0, "machines": ["smelter"], "in": [["ore", 1.0]], "out": [["ingot", 1.0]] }
      ]
    })JSON";
    const fs::path gdDir = dirA / "gd_sg_stub_ui";
    fs::create_directories(gdDir);
    const fs::path gdPath = gdDir / "game.json";
    {
        std::ofstream ofs(gdPath);
        ofs << manifest;
    }

    Application app;
    app.setInspectorOpen(true);
    app.createNewEditor(gdPath, dirA / "sg_stub_ui.fpp", "StubUI", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t sg = graph->addSubgraph("SmeltUnit", kRootSubgraphId, Vec2{300.0f, 100.0f});
    const uint64_t nImp = graph->addVirtualNode(NodeKind::ResourceSource, "ore", "Ore Stub");
    const uint64_t nSmelt = graph->addNode("Smelter", "smelt");
    const uint64_t nExp = graph->addVirtualNode(NodeKind::ResourceSink, "ingot", "Ingot Stub");
    for (uint64_t nid : {nImp, nSmelt, nExp}) {
        ASSERT_TRUE(graph->setNodeSubgraph(nid, sg));
    }
    const uint64_t pImpOut = graph->getNode(nImp)->output_ports[0];
    const uint64_t pSmeltIn = graph->getNode(nSmelt)->input_ports[0];
    const uint64_t pSmeltOut = graph->getNode(nSmelt)->output_ports[0];
    const uint64_t pExpIn = graph->getNode(nExp)->input_ports[0];
    ASSERT_NE(graph->addConnection(pImpOut, pSmeltIn), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(pSmeltOut, pExpIn), static_cast<uint64_t>(-1));
    ASSERT_TRUE(graph->setPortConstraint(pExpIn, 10.0, ConstraintMode::TARGET));
    editorRunSolve(*editor);

    auto renderApp = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    // 1. Subgraph Card renders with both stub pins; Inspector renders Promote & Unplug actions cleanly
    editorSelectCanvasItems(*editor, {}, {sg}, /*append=*/false);
    renderApp();
    {
        const SubgraphCanvasView& view = editor->getCachedCanvasView();
        ASSERT_EQ(view.subgraph_cards.size(), 1u);
        ASSERT_EQ(view.subgraph_cards[0].input_pins.size(), 1u);
        ASSERT_EQ(view.subgraph_cards[0].output_pins.size(), 1u);
        EXPECT_TRUE(view.subgraph_cards[0].input_pins[0].has_stub_terminals);
        EXPECT_TRUE(view.subgraph_cards[0].output_pins[0].has_stub_terminals);
    }

    // 2. Promote Terminals to Parent -> moves nImp & nExp to Root keeping wires & constraints!
    ASSERT_TRUE(editor->promoteSubgraphStubTerminalsToParent(sg));
    EXPECT_EQ(graph->getNode(nImp)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(graph->getNode(nExp)->subgraph_id, kRootSubgraphId);
    EXPECT_TRUE(graph->connectionExists(pImpOut, pSmeltIn));
    EXPECT_TRUE(graph->connectionExists(pSmeltOut, pExpIn));
    EXPECT_NEAR(graph->getPort(pExpIn)->user_constraint, 10.0, 1e-9);

    // 3. Step inside sg: pImpOut is now an incoming Boundary Portal -> Detach to Local Import!
    ASSERT_TRUE(editor->enterSubgraph(sg, true));
    renderApp();
    ASSERT_TRUE(editor->detachPortalToVirtualTerminal(pImpOut));
    EXPECT_FALSE(graph->connectionExists(pImpOut, pSmeltIn));
    ASSERT_EQ(editor->getSelectedNodeIds().size(), 1u);
    const uint64_t detachedImpId = editor->getSelectedNodeIds()[0];
    ASSERT_NE(graph->getNode(detachedImpId), nullptr);
    EXPECT_EQ(graph->getNode(detachedImpId)->kind, NodeKind::ResourceSource);
    EXPECT_EQ(graph->getNode(detachedImpId)->subgraph_id, sg);
    // Render Virtual Terminal Inspector (shows Local only + Move to Parent)
    renderApp();

    // Undo detach restores portal wire, undo promote puts stubs back inside sg
    editor->undo();
    EXPECT_TRUE(graph->connectionExists(pImpOut, pSmeltIn));
    editor->undo();
    EXPECT_EQ(graph->getNode(nImp)->subgraph_id, sg);
    EXPECT_EQ(graph->getNode(nExp)->subgraph_id, sg);

    // 4. Unplug Internal Terminals -> deletes nImp & nExp leaving unwired recipe ports on Smelter
    ASSERT_TRUE(editor->enterSubgraph(kRootSubgraphId, false));
    ASSERT_TRUE(editor->unplugSubgraphStubTerminals(sg));
    EXPECT_EQ(graph->getNode(nImp), nullptr);
    EXPECT_EQ(graph->getNode(nExp), nullptr);
    renderApp();
    {
        const SubgraphCanvasView& view = editor->getCachedCanvasView();
        ASSERT_EQ(view.subgraph_cards.size(), 1u);
        ASSERT_EQ(view.subgraph_cards[0].input_pins.size(), 1u);
        EXPECT_TRUE(view.subgraph_cards[0].input_pins[0].has_unwired_ports);
        EXPECT_FALSE(view.subgraph_cards[0].input_pins[0].has_stub_terminals);
    }
    editor->undo();
    ASSERT_NE(graph->getNode(nImp), nullptr);
    ASSERT_NE(graph->getNode(nExp), nullptr);
}

TEST_F(ApplicationLifecycleTest, SubgraphInspector_BigSubgraphSelectionCachesSelectionAndCollapsesBoundaryPorts) {
    GameData gd;
    gd.game.id = "big_sg_perf_game";
    gd.game.name = "BigSubgraphPerfGame";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "ore", "Iron Ore");
    gamedata::upsertResource(gd, "ingot", "Iron Ingot");
    gamedata::upsertMachine(gd, "smelter", "Smelter", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "smelt", "Smelt Iron", 1.0, {"smelter"}, {{"ore", 1.0}}, {{"ingot", 1.0}});

    Application app;
    addEditorDirectly(app, std::make_unique<FactoryNodeEditor>(gd, dirA / "big_sg_perf.fpp", "BigSgPerf"));
    FactoryNodeEditor* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);

    // Build a 400-node subgraph (400 unwired input ports + 400 unwired output ports = 800 boundary ports).
    const uint64_t bigSg = graph->addSubgraph("BigFactory", kRootSubgraphId, Vec2{100.0f, 100.0f});
    for (int i = 0; i < 400; ++i) {
        const uint64_t nid = graph->addNode("Smelter_" + std::to_string(i), "smelt", "smelter");
        graph->setNodePosition(nid, Vec2{static_cast<float>(i % 20) * 240.0f, static_cast<float>(i / 20) * 160.0f});
        graph->setNodeSubgraph(nid, bigSg);
    }

    app.setInspectorOpen(true);
    app.setTotalsOpen(true);

    auto renderApp = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::EndFrame();
    };

    renderApp();
    editorSelectCanvasItems(*editor, {}, {bigSg}, /*append=*/false);
    renderApp();
    renderApp();

    // Expanded selection count must reflect all 400 inner nodes and stay cached across frames.
    EXPECT_EQ(editor->getExpandedSelectedNodeCount(), 400u);
    const size_t expRecomputesAfterWarmup = editor->getExpandedSelectionRecomputeCount();
    EXPECT_EQ(expRecomputesAfterWarmup, 1u);

    const auto tStart = std::chrono::steady_clock::now();
    for (int f = 0; f < 5; ++f) {
        renderApp();
    }
    const double avgMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - tStart).count() / 5.0;

    // 0 recomputations across 5 frames with Inspector + Totals & Balance open!
    EXPECT_EQ(editor->getExpandedSelectionRecomputeCount(), expRecomputesAfterWarmup);
    LOG(INFO) << "[Big Subgraph Selected (400 nodes / 800 boundary ports)] avgFrame=" << avgMs << "ms";
    EXPECT_LT(avgMs, 200.0);

    // Mutating topology invalidates cached expanded selection count cleanly.
    const uint64_t extraNode = graph->addNode("Extra", "smelt", "smelter");
    graph->setNodeSubgraph(extraNode, bigSg);
    renderApp();
    EXPECT_EQ(editor->getExpandedSelectedNodeCount(), 401u);
    EXPECT_GT(editor->getExpandedSelectionRecomputeCount(), expRecomputesAfterWarmup);
}

