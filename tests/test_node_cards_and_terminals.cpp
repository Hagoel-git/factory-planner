#include <gtest/gtest.h>

#include "common/CopyBuffer.h"
#include "core/data/GameDataLoader.h"
#include "core/data/NodeEvaluator.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/GraphDiagnostics.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/ScopedTotals.h"
#include "services/UndoRedoSystem.h"

namespace {

gamedata::GamePackage loadCardTestPackage(const std::string& manifestJson) {
    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    const bool ok = gamedata::loadGamePackageFromMemory(manifestJson, {}, pkg, report);
    EXPECT_TRUE(ok) << (report.errors.empty() ? "" : report.errors.front().formatted);
    return pkg;
}

const char* kNodeCardsManifest = R"JSON({
  "schema_version": 4,
  "game": { "id": "cards_test", "name": "Node Cards Test", "data_version": "1.0" },
  "units": { "recipe_time": "s", "default_rate": "s" },
  "resource_kinds": {
    "item": { "label": "Item", "color": "#4ADE80" },
    "fluid": { "label": "Fluid", "color": "#38BDF8" }
  },
  "resources": [
    { "id": "crude_oil", "name": "Crude Oil", "kind": "fluid" },
    { "id": "naphtha", "name": "Naphtha", "kind": "fluid" },
    { "id": "ethylene", "name": "Ethylene", "kind": "fluid" },
    { "id": "polyethylene", "name": "Polyethylene", "kind": "item" },
    { "id": "circuit", "name": "Programmed Circuit", "kind": "item" },
    { "id": "f01", "name": "Fraction 1", "kind": "fluid" },
    { "id": "f02", "name": "Fraction 2", "kind": "fluid" },
    { "id": "f03", "name": "Fraction 3", "kind": "fluid" },
    { "id": "f04", "name": "Fraction 4", "kind": "fluid" },
    { "id": "f05", "name": "Fraction 5", "kind": "fluid" },
    { "id": "f06", "name": "Fraction 6", "kind": "fluid" },
    { "id": "f07", "name": "Fraction 7", "kind": "fluid" },
    { "id": "f08", "name": "Fraction 8", "kind": "fluid" },
    { "id": "f09", "name": "Fraction 9", "kind": "fluid" },
    { "id": "f10", "name": "Fraction 10", "kind": "fluid" },
    { "id": "f11", "name": "Fraction 11", "kind": "fluid" },
    { "id": "f12", "name": "Fraction 12", "kind": "fluid" },
    { "id": "f13", "name": "Fraction 13", "kind": "fluid" },
    { "id": "f14", "name": "Fraction 14", "kind": "fluid" },
    { "id": "f15", "name": "Fraction 15", "kind": "fluid" },
    { "id": "f16", "name": "Fraction 16", "kind": "fluid" }
  ],
  "option_sets": {
    "voltage": {
      "attrs": { "speed": { "type": "number", "default": 1 } },
      "options": [
        { "key": "lv", "label": "Low Voltage", "badge_label": "LV", "badge_color": "#CCCCCC", "attrs": { "speed": 1 } },
        { "key": "hv", "label": "High Voltage", "badge_label": "HV", "badge_color": "#F59E0B", "attrs": { "speed": 2 } }
      ]
    }
  },
  "parameters": {
    "tier": {
      "label": "Tier",
      "type": "enum",
      "option_set": "voltage",
      "default": "lv"
    },
    "overclock": {
      "label": "Overclock",
      "type": "number",
      "min": "50",
      "max": "250",
      "default": 100
    }
  },
  "metrics": {
    "power": {
      "label": "Power",
      "unit": "MW",
      "display": ["body", "totals"],
      "aggregate": "sum"
    }
  },
  "profiles": {
    "tiered_chem": {
      "params": ["tier", "overclock"],
      "icon_param": "tier",
      "icon_badge": { "param": "tier", "position": "bottom_right" },
      "craft_time": "recipe.time / (param.tier.speed * (param.overclock / 100))",
      "metrics": {
        "power": { "per_machine": "10 * param.tier.speed" }
      },
      "node_view": {
        "header_badges": [
          { "param": "tier" },
          { "setup": true }
        ],
        "rows": [
          { "kind": "param", "id": "overclock" },
          { "kind": "metric", "id": "power" },
          { "kind": "text", "label": "Speed", "expr": "param.tier.speed", "format": "%.0fx" }
        ]
      }
    }
  },
  "machines": [
    { "id": "chem_reactor", "name": "Chemical Reactor", "profile": "tiered_chem" },
    { "id": "dist_tower", "name": "Distillation Tower", "profile": "tiered_chem" }
  ],
  "recipes": [
    {
      "id": "crack_oil",
      "name": "Crack Crude Oil",
      "machines": ["chem_reactor"],
      "time": 1.0,
      "setup": [["circuit", 2]],
      "in": [{ "res": "crude_oil", "amount": 100 }],
      "out": [{ "res": "ethylene", "amount": 100 }, { "res": "naphtha", "amount": 50 }]
    },
    {
      "id": "make_pe",
      "name": "Polymerize Ethylene",
      "machines": ["chem_reactor"],
      "time": 1.0,
      "in": [{ "res": "ethylene", "amount": 100 }],
      "out": [{ "res": "polyethylene", "amount": 100 }]
    },
    {
      "id": "distill_16",
      "name": "Distill Heavy Mix",
      "machines": ["dist_tower"],
      "time": 1.0,
      "in": [{ "res": "crude_oil", "amount": 160 }],
      "out": [
        { "res": "f01", "amount": 10 }, { "res": "f02", "amount": 10 },
        { "res": "f03", "amount": 10 }, { "res": "f04", "amount": 10 },
        { "res": "f05", "amount": 10 }, { "res": "f06", "amount": 10 },
        { "res": "f07", "amount": 10 }, { "res": "f08", "amount": 10 },
        { "res": "f09", "amount": 10 }, { "res": "f10", "amount": 10 },
        { "res": "f11", "amount": 10 }, { "res": "f12", "amount": 10 },
        { "res": "f13", "amount": 10 }, { "res": "f14", "amount": 10 },
        { "res": "f15", "amount": 10 }, { "res": "f16", "amount": 10 }
      ]
    }
  ]
})JSON";

} // namespace

TEST(NodeCardsAndTerminalsTest, NodeLayout_DensityPresetsNodeViewAnd16PinDistillationTower) {
    const gamedata::GamePackage pkg = loadCardTestPackage(kNodeCardsManifest);
    FactoryGraph graph(pkg);
    const uint64_t nCrack = graph.addNode("Crack Crude Oil", "crack_oil");
    ASSERT_NE(nCrack, static_cast<uint64_t>(-1));
    ASSERT_TRUE(graph.setNodeParam(nCrack, "tier", gamedata::ParamValue::string("hv")));

    FactorySolver solver;
    ASSERT_EQ(solver.solve(graph).status, FactorySolver::SolverResultStatus::SUCCESS);

    const Node* node = graph.getNode(nCrack);
    const gamedata::NodeEval* eval = graph.getNodeEval(nCrack);
    ASSERT_NE(node, nullptr);
    ASSERT_NE(eval, nullptr);

    // Dynamic icon_param + icon_badge resolution
    const gamedata::ResolvedNodeIcon iconRes = gamedata::resolveNodeIcon(pkg, node->machine_key, *eval);
    EXPECT_EQ(iconRes.icon_id, "chem_reactor_hv");
    EXPECT_EQ(iconRes.fallback_icon_id, "chem_reactor");
    EXPECT_TRUE(iconRes.has_badge);
    EXPECT_EQ(iconRes.badge_position, gamedata::IconBadgePosition::BottomRight);
    EXPECT_EQ(iconRes.badge_label, "HV");
    EXPECT_EQ(iconRes.badge_color, "#F59E0B");

    const gamedata::EvaluatedNodeView nv = gamedata::evaluateNodeView(
        pkg, node->machine_key, node->selected_recipe_key, *eval, solver.getNodeMetrics(nCrack));
    ASSERT_EQ(nv.header_badges.size(), 2u);
    ASSERT_EQ(nv.rows.size(), 3u);

    // 1. Minimal density: no header, no body rows, no resource names, compact width
    const NodeLayout layMin = computeNodeLayout(*node, pkg, NodeDensity::Minimal, eval, &nv);
    EXPECT_FALSE(layMin.isTerminal);
    EXPECT_FALSE(layMin.showHeader);
    EXPECT_FALSE(layMin.showBodyExtras);
    EXPECT_FALSE(layMin.showResourceNames);
    EXPECT_FALSE(layMin.showMachineSubtitle);
    EXPECT_TRUE(layMin.bodyRowRects.empty());
    EXPECT_EQ(layMin.inputPinRects.size(), 1u);
    EXPECT_EQ(layMin.outputPinRects.size(), 2u);
    EXPECT_FLOAT_EQ(layMin.outsideLabelGutter, NodeLayoutMetrics::kOutsideLabelGutter);

    // 2. Default density: header + full-width footer with 3 node_view rows, uniform machine icon
    const NodeLayout layDef = computeNodeLayout(*node, pkg, NodeDensity::Default, eval, &nv);
    EXPECT_TRUE(layDef.showHeader);
    EXPECT_TRUE(layDef.showBodyExtras);
    EXPECT_FALSE(layDef.showResourceNames);
    EXPECT_FALSE(layDef.showMachineSubtitle);
    EXPECT_EQ(layDef.bodyRowRects.size(), 3u);
    EXPECT_GT(layDef.footerRect.height(), 0.0f);
    EXPECT_FLOAT_EQ(layDef.machineIconRect.width(), NodeLayoutMetrics::kMachineIconSize);
    EXPECT_GE(layDef.bodyRowRects[0].min.y, layDef.middleColumnRect.max.y);
    EXPECT_GT(layDef.size.y, layMin.size.y);

    // 3. Detailed density: header + footer rows + resource names + machine subtitle
    const NodeLayout layDet = computeNodeLayout(*node, pkg, NodeDensity::Detailed, eval, &nv);
    EXPECT_TRUE(layDet.showHeader);
    EXPECT_TRUE(layDet.showBodyExtras);
    EXPECT_TRUE(layDet.showResourceNames);
    EXPECT_TRUE(layDet.showMachineSubtitle);
    EXPECT_EQ(layDet.bodyRowRects.size(), 3u);
    EXPECT_GT(layDet.size.x, layDef.size.x);
    EXPECT_GT(layDet.size.y, layDef.size.y);
    EXPECT_GT(layDet.machineSubtitleRect.height(), 0.0f);

    // Pin row geometry checks: sockets centered strictly on outer card edges,
    // 2px accent strip outside 1.5px padded icon frame, tight hitbox not intruding into labels
    const PinRowGeometry inGeom = computePinRowGeometry(layDet.inputPinRects[0], true, layDet.size.x, true);
    EXPECT_FLOAT_EQ(inGeom.socketCenter.x, 0.0f);
    EXPECT_FLOAT_EQ(inGeom.accentRect.width(), NodeLayoutMetrics::kPinAccentWidth);
    EXPECT_LT(inGeom.accentRect.max.x, inGeom.iconFrameRect.min.x);
    EXPECT_FLOAT_EQ(inGeom.iconInnerRect.width(), NodeLayoutMetrics::kPinIconInnerSize);
    EXPECT_FLOAT_EQ(inGeom.iconFrameRect.width(), NodeLayoutMetrics::kPinIconOuterSize);
    EXPECT_GT(inGeom.glyphCenter.x, inGeom.iconFrameRect.max.x);
    EXPECT_GT(inGeom.labelRect.min.x, inGeom.glyphCenter.x);
    EXPECT_LE(inGeom.hitRect.max.x, inGeom.iconFrameRect.max.x + 2.5f);
    EXPECT_LT(inGeom.hitRect.max.x, inGeom.labelRect.min.x);

    const PinRowGeometry outGeom = computePinRowGeometry(layDet.outputPinRects[0], false, layDet.size.x, true);
    EXPECT_FLOAT_EQ(outGeom.socketCenter.x, layDet.size.x);
    EXPECT_FLOAT_EQ(outGeom.accentRect.width(), NodeLayoutMetrics::kPinAccentWidth);
    EXPECT_GT(outGeom.accentRect.min.x, outGeom.iconFrameRect.max.x);
    EXPECT_LT(outGeom.glyphCenter.x, outGeom.iconFrameRect.min.x);
    EXPECT_LT(outGeom.labelRect.max.x, outGeom.glyphCenter.x);
    EXPECT_GE(outGeom.hitRect.min.x, outGeom.iconFrameRect.min.x - 2.5f);
    EXPECT_GT(outGeom.hitRect.min.x, outGeom.labelRect.max.x);

    // 4. 16-pin GTNH Distillation Tower stacked rows: uniform machine icon + strictly non-overlapping rows and outside pills
    const uint64_t nDist = graph.addNode("Distill Heavy Mix", "distill_16");
    ASSERT_NE(nDist, static_cast<uint64_t>(-1));
    const NodeLayout layDist = computeNodeLayout(
        *graph.getNode(nDist), pkg, NodeDensity::Default, graph.getNodeEval(nDist));
    ASSERT_EQ(layDist.outputPinRects.size(), 16u);
    EXPECT_FLOAT_EQ(layDist.machineIconRect.width(), NodeLayoutMetrics::kMachineIconSize);
    const NodeLayout layDistGlyph = computeNodeLayout(
        *graph.getNode(nDist), pkg, NodeDensity::Default, graph.getNodeEval(nDist), nullptr, false, true);
    EXPECT_GT(layDistGlyph.rightColumnRect.width(), layDist.rightColumnRect.width());
    const NodeLayout layDistBothGlyphs = computeNodeLayout(
        *graph.getNode(nDist), pkg, NodeDensity::Default, graph.getNodeEval(nDist), nullptr, true, true);
    EXPECT_GT(layDistBothGlyphs.size.x, layDist.size.x);
    const float maxOutsidePillH = NodeLayoutMetrics::kPinRowHeight - 2.0f;
    for (size_t i = 1; i < layDist.outputPinRects.size(); ++i) {
        const float prevCenterY = (layDist.outputPinRects[i - 1].min.y + layDist.outputPinRects[i - 1].max.y) * 0.5f;
        const float curCenterY = (layDist.outputPinRects[i].min.y + layDist.outputPinRects[i].max.y) * 0.5f;
        EXPECT_GT(layDist.outputPinRects[i].min.y, layDist.outputPinRects[i - 1].max.y);
        EXPECT_GT(curCenterY - prevCenterY, maxOutsidePillH);
    }
}

TEST(NodeCardsAndTerminalsTest, NodeLayout_VirtualTerminalCompactCards) {
    const gamedata::GamePackage pkg = loadCardTestPackage(kNodeCardsManifest);
    FactoryGraph graph(pkg);
    const uint64_t nSrc = graph.addVirtualNode(NodeKind::ResourceSource, "crude_oil");
    const uint64_t nSnk = graph.addVirtualNode(NodeKind::ResourceSink, "ethylene");
    ASSERT_NE(nSrc, static_cast<uint64_t>(-1));
    ASSERT_NE(nSnk, static_cast<uint64_t>(-1));

    const NodeLayout srcMin = computeNodeLayout(*graph.getNode(nSrc), pkg, NodeDensity::Minimal);
    EXPECT_TRUE(srcMin.isTerminal);
    EXPECT_TRUE(srcMin.isTerminalSource);
    EXPECT_FALSE(srcMin.showHeader);
    EXPECT_FALSE(srcMin.showResourceNames);
    EXPECT_FLOAT_EQ(srcMin.size.x, NodeLayoutMetrics::kTerminalWidthCompact);
    EXPECT_FLOAT_EQ(srcMin.size.y, NodeLayoutMetrics::kTerminalHeight);
    EXPECT_EQ(srcMin.outputPinRects.size(), 1u);
    EXPECT_TRUE(srcMin.inputPinRects.empty());

    const NodeLayout srcDef = computeNodeLayout(*graph.getNode(nSrc), pkg, NodeDensity::Default);
    EXPECT_TRUE(srcDef.showResourceNames);
    EXPECT_FLOAT_EQ(srcDef.size.x, NodeLayoutMetrics::kTerminalWidthDefault);
    EXPECT_GT(srcDef.terminalLabelRect.width(), 40.0f);
    const PinRowGeometry srcPin = computePinRowGeometry(srcDef.outputPinRects[0], false, srcDef.size.x, false);
    EXPECT_FLOAT_EQ(srcPin.socketCenter.x, srcDef.size.x);

    const NodeLayout snkDef = computeNodeLayout(*graph.getNode(nSnk), pkg, NodeDensity::Default);
    EXPECT_TRUE(snkDef.isTerminal);
    EXPECT_FALSE(snkDef.isTerminalSource);
    EXPECT_EQ(snkDef.inputPinRects.size(), 1u);
    EXPECT_TRUE(snkDef.outputPinRects.empty());
    const PinRowGeometry snkPin = computePinRowGeometry(snkDef.inputPinRects[0], true, snkDef.size.x, false);
    EXPECT_FLOAT_EQ(snkPin.socketCenter.x, 0.0f);
}

TEST(NodeCardsAndTerminalsTest, ResolvePinVisualState_AllSocketsAccentsGlyphsAndOutsideLabels) {
    // Unconnected input -> HollowDiamond, UnconnectedInput, outside label shown
    const PinVisualState rawIn = resolvePinVisualState(
        true, false, -1.0, ConstraintMode::AUTO, ConstraintMode::AUTO, 0.0, -1.0, false, false, false);
    EXPECT_EQ(rawIn.socket_shape, PinSocketShape::HollowDiamond);
    EXPECT_EQ(rawIn.accent, PinStatusAccent::UnconnectedInput);
    EXPECT_EQ(rawIn.constraint_glyph, ConstraintGlyphKind::None);
    EXPECT_TRUE(rawIn.show_outside_label);

    // Unconnected output -> HollowCircle, UnconnectedOutput, outside label shown
    const PinVisualState rawOut = resolvePinVisualState(
        false, false, -1.0, ConstraintMode::AUTO, ConstraintMode::AUTO, 50.0, -1.0, false, false, false);
    EXPECT_EQ(rawOut.socket_shape, PinSocketShape::HollowCircle);
    EXPECT_EQ(rawOut.accent, PinStatusAccent::UnconnectedOutput);
    EXPECT_TRUE(rawOut.show_outside_label);

    // Wired output with unconsumed excess -> DoubleRingCircle, Excess, outside label shown
    const PinVisualState excessOut = resolvePinVisualState(
        false, true, -1.0, ConstraintMode::AUTO, ConstraintMode::AUTO, 25.0, -1.0, false, false, false);
    EXPECT_EQ(excessOut.socket_shape, PinSocketShape::DoubleRingCircle);
    EXPECT_EQ(excessOut.accent, PinStatusAccent::Excess);
    EXPECT_TRUE(excessOut.has_excess);
    EXPECT_TRUE(excessOut.show_outside_label);

    // Normal wired pin (no constraint, no excess) -> FilledCircle, None, no outside label
    const PinVisualState wiredOk = resolvePinVisualState(
        false, true, -1.0, ConstraintMode::AUTO, ConstraintMode::AUTO, 0.0, -1.0, false, false, false);
    EXPECT_EQ(wiredOk.socket_shape, PinSocketShape::FilledCircle);
    EXPECT_EQ(wiredOk.accent, PinStatusAccent::None);
    EXPECT_EQ(wiredOk.constraint_glyph, ConstraintGlyphKind::None);
    EXPECT_FALSE(wiredOk.show_outside_label);

    // Wired bottlenecked target -> Bottlenecked accent, Target glyph, outside label + saturation
    const PinVisualState bottleTarget = resolvePinVisualState(
        false, true, 100.0, ConstraintMode::AUTO, ConstraintMode::TARGET, 0.0, 0.5, true, false, false);
    EXPECT_EQ(bottleTarget.socket_shape, PinSocketShape::FilledCircle);
    EXPECT_EQ(bottleTarget.accent, PinStatusAccent::Bottlenecked);
    EXPECT_EQ(bottleTarget.constraint_glyph, ConstraintGlyphKind::Target);
    EXPECT_TRUE(bottleTarget.is_bottlenecked);
    EXPECT_TRUE(bottleTarget.show_outside_label);
    EXPECT_DOUBLE_EQ(bottleTarget.saturation, 0.5);

    // Binding cap vs slack cap
    const PinVisualState bindingCap = resolvePinVisualState(
        false, true, 30.0, ConstraintMode::LIMIT, ConstraintMode::LIMIT, 0.0, -1.0, false, true, false);
    EXPECT_EQ(bindingCap.constraint_glyph, ConstraintGlyphKind::Limit);
    EXPECT_TRUE(bindingCap.is_active_cap);
    EXPECT_FALSE(bindingCap.show_outside_label);

    const PinVisualState slackCap = resolvePinVisualState(
        false, true, 500.0, ConstraintMode::LIMIT, ConstraintMode::LIMIT, 0.0, -1.0, false, false, false);
    EXPECT_EQ(slackCap.constraint_glyph, ConstraintGlyphKind::Limit);
    EXPECT_FALSE(slackCap.is_active_cap);

    // Unrated PUSH
    const PinVisualState unratedPush = resolvePinVisualState(
        false, true, -1.0, ConstraintMode::PUSH, ConstraintMode::PUSH, 0.0, -1.0, false, false, false);
    EXPECT_EQ(unratedPush.constraint_glyph, ConstraintGlyphKind::Push);

    // Invalid formula overrides accent & glyph
    const PinVisualState errPin = resolvePinVisualState(
        true, true, -1.0, ConstraintMode::AUTO, ConstraintMode::AUTO, 0.0, -1.0, false, false, true);
    EXPECT_EQ(errPin.accent, PinStatusAccent::InvalidFormula);
    EXPECT_EQ(errPin.constraint_glyph, ConstraintGlyphKind::Error);
    EXPECT_TRUE(errPin.has_formula_error);
}

TEST(NodeCardsAndTerminalsTest, EvaluatePinDragHighlight_CompatibleIncompatibleAndSource) {
    constexpr uint64_t kNone = static_cast<uint64_t>(-1);
    EXPECT_EQ(evaluatePinDragHighlight(kNone, kNone, false, "ethylene", 10, 2, true, "ethylene", true),
              PinDragHighlight::Neutral);
    EXPECT_EQ(evaluatePinDragHighlight(1, 100, false, "ethylene", 1, 100, false, "ethylene", true),
              PinDragHighlight::SourcePin);
    EXPECT_EQ(evaluatePinDragHighlight(1, 100, false, "ethylene", 2, 200, true, "ethylene", true),
              PinDragHighlight::Compatible);
    // Same direction -> incompatible
    EXPECT_EQ(evaluatePinDragHighlight(1, 100, false, "ethylene", 2, 200, false, "ethylene", true),
              PinDragHighlight::Incompatible);
    // Different resource -> incompatible
    EXPECT_EQ(evaluatePinDragHighlight(1, 100, false, "ethylene", 2, 200, true, "naphtha", true),
              PinDragHighlight::Incompatible);
    // Same node -> incompatible
    EXPECT_EQ(evaluatePinDragHighlight(1, 100, false, "ethylene", 2, 100, true, "ethylene", true),
              PinDragHighlight::Incompatible);
    // Inactive pin -> incompatible
    EXPECT_EQ(evaluatePinDragHighlight(1, 100, false, "ethylene", 2, 200, true, "ethylene", false),
              PinDragHighlight::Incompatible);
}

TEST(NodeCardsAndTerminalsTest, VirtualTerminals_SerializationUndoPasteTotalsProblemsAndExplorer) {
    const gamedata::GamePackage pkg = loadCardTestPackage(kNodeCardsManifest);
    FactoryGraph graph(pkg);

    const uint64_t nCrack = graph.addNode("Crack Crude Oil", "crack_oil");
    const uint64_t nPe = graph.addNode("Polymerize Ethylene", "make_pe");
    ASSERT_NE(nCrack, static_cast<uint64_t>(-1));
    ASSERT_NE(nPe, static_cast<uint64_t>(-1));
    ASSERT_NE(graph.addConnection(graph.getPortBySlot(nCrack, "out:0")->id,
                                  graph.getPortBySlot(nPe, "in:0")->id),
              static_cast<uint64_t>(-1));

    // 1. Atomic AddVirtualNodeCommand + Undo/Redo symmetry
    UndoRedoManager undoMgr(50);
    uint64_t srcNodeId = static_cast<uint64_t>(-1);
    uint64_t srcPortId = static_cast<uint64_t>(-1);
    uint64_t srcConnId = static_cast<uint64_t>(-1);
    {
        auto cmd = std::make_unique<AddVirtualNodeCommand>(
            NodeKind::ResourceSource, "crude_oil",
            graph.getPortBySlot(nCrack, "in:0")->id, Vec2{-200.0f, 0.0f});
        auto* raw = cmd.get();
        undoMgr.executeCommand(std::move(cmd), graph);
        srcNodeId = raw->getCreatedNodeId();
        srcPortId = raw->getCreatedPortId();
        srcConnId = raw->getCreatedConnectionId();
        ASSERT_NE(srcNodeId, static_cast<uint64_t>(-1));
        ASSERT_NE(srcPortId, static_cast<uint64_t>(-1));
        ASSERT_NE(srcConnId, static_cast<uint64_t>(-1));
        ASSERT_NE(graph.getNode(srcNodeId), nullptr);
        ASSERT_NE(graph.getConnection(srcConnId), nullptr);
    }

    undoMgr.undo(graph);
    EXPECT_EQ(graph.getNode(srcNodeId), nullptr);
    EXPECT_EQ(graph.getConnection(srcConnId), nullptr);

    undoMgr.redo(graph);
    ASSERT_NE(graph.getNode(srcNodeId), nullptr);
    ASSERT_NE(graph.getPort(srcPortId), nullptr);
    ASSERT_NE(graph.getConnection(srcConnId), nullptr);

    // Add an Export terminal wired to Crack's Ethylene output
    uint64_t snkNodeId = static_cast<uint64_t>(-1);
    uint64_t snkPortId = static_cast<uint64_t>(-1);
    {
        auto cmd = std::make_unique<AddVirtualNodeCommand>(
            NodeKind::ResourceSink, "ethylene",
            graph.getPortBySlot(nCrack, "out:0")->id, Vec2{300.0f, 80.0f});
        auto* raw = cmd.get();
        undoMgr.executeCommand(std::move(cmd), graph);
        snkNodeId = raw->getCreatedNodeId();
        snkPortId = raw->getCreatedPortId();
    }

    // Set constraints: Import capped at 100 Crude Oil, PE targets 100, Export targets 50 -> bottlenecked by Import cap!
    ASSERT_TRUE(graph.setPortConstraint(srcPortId, 100.0, ConstraintMode::LIMIT));
    ASSERT_TRUE(graph.setPortConstraint(graph.getPortBySlot(nPe, "out:0")->id, 100.0, ConstraintMode::AUTO));
    ASSERT_TRUE(graph.setPortConstraint(snkPortId, 50.0, ConstraintMode::AUTO));

    FactorySolver solver;
    ASSERT_EQ(solver.solve(graph).status, FactorySolver::SolverResultStatus::SUCCESS);

    // 2. Scoped Totals: ResourceSource -> Imports, ResourceSink -> Exports, excluded from Machine BOM & NodeList
    const auto sections = resolveTotalsSections(pkg);
    const ScopedTotalsResult totals = computeScopedTotals(graph, solver, TotalsScope::Project, {}, sections);
    bool foundImportCrude = false;
    bool foundExportEthylene = false;
    bool foundExportPe = false;
    bool foundMachineCrack = false;
    for (const auto& sec : totals.sections) {
        if (sec.kind == gamedata::PanelBlockKind::ResourceBalance) {
            for (const auto& row : sec.balance.inputs) {
                if (row.resource_key == "crude_oil") {
                    foundImportCrude = true;
                    EXPECT_NEAR(row.rate_per_s, 100.0, 1e-6);
                }
            }
            for (const auto& row : sec.balance.outputs) {
                if (row.resource_key == "ethylene") {
                    foundExportEthylene = true;
                    EXPECT_GT(row.rate_per_s, 0.0);
                }
                if (row.resource_key == "polyethylene") {
                    foundExportPe = true;
                    EXPECT_GT(row.rate_per_s, 0.0);
                }
            }
        } else if (sec.kind == gamedata::PanelBlockKind::GroupBreakdown) {
            for (const auto& row : sec.groups) {
                if (row.bucket_key == "chem_reactor") {
                    foundMachineCrack = true;
                }
                // Virtual terminals have empty machine_key and must never appear in Machine BOM
                EXPECT_FALSE(row.bucket_key.empty());
            }
        }
    }
    EXPECT_TRUE(foundImportCrude);
    EXPECT_TRUE(foundExportEthylene);
    EXPECT_TRUE(foundExportPe);
    EXPECT_TRUE(foundMachineCrack);

    // 3. Problems panel diagnostics: bottleneck carries "Limited by ..." and valid cause node_id
    const std::vector<GraphProblem> probs = collectProblems(graph, solver);
    bool foundAttributedBottleneck = false;
    for (const auto& prob : probs) {
        if (prob.severity == ProblemSeverity::Bottleneck) {
            EXPECT_NE(prob.message.find("Limited by"), std::string::npos) << prob.message;
            ASSERT_FALSE(prob.causes.empty());
            EXPECT_EQ(prob.causes[0].node_id, srcNodeId);
            EXPECT_EQ(prob.causes[0].port_id, srcPortId);
            foundAttributedBottleneck = true;
        }
    }
    EXPECT_TRUE(foundAttributedBottleneck);

    // 4. Graph Explorer search finds virtual terminals by "import" / "export" and resource name
    const auto importHits = filterExplorerNodes(graph, solver, "import crude");
    ASSERT_EQ(importHits.size(), 1u);
    EXPECT_EQ(importHits[0].node_id, srcNodeId);
    EXPECT_EQ(importHits[0].kind, NodeKind::ResourceSource);
    EXPECT_EQ(importHits[0].virtual_resource_key, "crude_oil");

    const auto exportHits = filterExplorerNodes(graph, solver, "export ethylene");
    ASSERT_EQ(exportHits.size(), 1u);
    EXPECT_EQ(exportHits[0].node_id, snkNodeId);
    EXPECT_EQ(exportHits[0].kind, NodeKind::ResourceSink);

    // 5. .fpp v2 serialization round-trip (non-breaking: recipe nodes omit "kind"; terminals persist & round-trip)
    const nlohmann::json saved = graph.serialize();
    bool sawRecipeWithoutKind = false;
    bool sawSourceKind = false;
    bool sawSinkKind = false;
    for (const auto& nj : saved.at("nodes")) {
        if (!nj.contains("kind")) {
            sawRecipeWithoutKind = true;
        } else if (nj.at("kind") == "resource_source") {
            sawSourceKind = true;
            EXPECT_EQ(nj.at("resource"), "crude_oil");
        } else if (nj.at("kind") == "resource_sink") {
            sawSinkKind = true;
            EXPECT_EQ(nj.at("resource"), "ethylene");
        }
    }
    EXPECT_TRUE(sawRecipeWithoutKind);
    EXPECT_TRUE(sawSourceKind);
    EXPECT_TRUE(sawSinkKind);

    FactoryGraph loaded(pkg);
    ASSERT_TRUE(loaded.deserialize(saved, pkg));
    ASSERT_EQ(loaded.getNodes().size(), graph.getNodes().size());
    ASSERT_EQ(loaded.getConnections().size(), graph.getConnections().size());
    const Node* loadedSrc = loaded.getNode(srcNodeId);
    const Node* loadedSnk = loaded.getNode(snkNodeId);
    ASSERT_NE(loadedSrc, nullptr);
    ASSERT_NE(loadedSnk, nullptr);
    EXPECT_EQ(loadedSrc->kind, NodeKind::ResourceSource);
    EXPECT_EQ(loadedSrc->virtual_resource_key, "crude_oil");
    EXPECT_EQ(loadedSnk->kind, NodeKind::ResourceSink);
    EXPECT_EQ(loadedSnk->virtual_resource_key, "ethylene");
    EXPECT_NEAR(loaded.getPortBySlot(srcNodeId, "out:0")->user_constraint, 100.0, 1e-6);
    EXPECT_EQ(loaded.getPortBySlot(srcNodeId, "out:0")->constraint_mode, ConstraintMode::LIMIT);

    // 6. Unresolved virtual terminal preservation on missing resource key
    nlohmann::json missingResDoc = saved;
    for (auto& nj : missingResDoc.at("nodes")) {
        if (nj.contains("kind") && nj.at("kind") == "resource_source") {
            nj["resource"] = "deleted_mod_ore";
        }
    }
    FactoryGraph loadedMissing(pkg);
    ASSERT_TRUE(loadedMissing.deserialize(missingResDoc, pkg));
    const Node* unresSrc = loadedMissing.getNode(srcNodeId);
    ASSERT_NE(unresSrc, nullptr);
    EXPECT_TRUE(unresSrc->is_unresolved);
    EXPECT_EQ(unresSrc->virtual_resource_key, "deleted_mod_ore");
    const nlohmann::json reSavedMissing = loadedMissing.serialize();
    bool preservedMissingKey = false;
    for (const auto& nj : reSavedMissing.at("nodes")) {
        if (nj.value("id", static_cast<uint64_t>(-1)) == srcNodeId) {
            preservedMissingKey = (nj.value("resource", "") == "deleted_mod_ore");
        }
    }
    EXPECT_TRUE(preservedMissingKey);

    FactorySolver missingSolver;
    ASSERT_EQ(missingSolver.solve(loadedMissing).status, FactorySolver::SolverResultStatus::SUCCESS);
    const auto missingProbs = collectProblems(loadedMissing, missingSolver);
    bool foundUnresolvedTermProb = false;
    for (const auto& p : missingProbs) {
        if (p.node_id == srcNodeId && p.severity == ProblemSeverity::Error) {
            foundUnresolvedTermProb = true;
        }
    }
    EXPECT_TRUE(foundUnresolvedTermProb);

    // 7. PasteCommand with virtual terminal + recipe node + internal wire
    CopyBuffer buf;
    buf.nodes.emplace(srcNodeId, *graph.getNode(srcNodeId));
    buf.nodes.emplace(nCrack, *graph.getNode(nCrack));
    for (uint64_t pid : graph.getNode(srcNodeId)->output_ports) {
        buf.ports.emplace(pid, *graph.getPort(pid));
    }
    for (uint64_t pid : graph.getNode(nCrack)->input_ports) {
        buf.ports.emplace(pid, *graph.getPort(pid));
    }
    for (uint64_t pid : graph.getNode(nCrack)->output_ports) {
        buf.ports.emplace(pid, *graph.getPort(pid));
    }
    buf.connections.insert(*graph.getConnection(srcConnId));

    const size_t nodesBefore = graph.getNodes().size();
    const size_t connsBefore = graph.getConnections().size();
    auto pasteCmd = std::make_unique<PasteCommand>(buf, false, Vec2{50.0f, 50.0f});
    undoMgr.executeCommand(std::move(pasteCmd), graph);
    EXPECT_EQ(graph.getNodes().size(), nodesBefore + 2);
    EXPECT_EQ(graph.getConnections().size(), connsBefore + 1);

    int sourceTerminalCount = 0;
    for (const auto& n : graph.getNodes()) {
        if (n.kind == NodeKind::ResourceSource && n.virtual_resource_key == "crude_oil") {
            ++sourceTerminalCount;
        }
    }
    EXPECT_EQ(sourceTerminalCount, 2);

    undoMgr.undo(graph);
    EXPECT_EQ(graph.getNodes().size(), nodesBefore);
    EXPECT_EQ(graph.getConnections().size(), connsBefore);
}

TEST(NodeCardsAndTerminalsTest, HeaderBadgesReserveModestWidthWithoutBreakingDensityOrder) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "header_badge_width_test", "name": "Header Badge Width Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "option_sets": {
        "sloops": {
          "options": [
            { "key": "0", "label": "0" },
            { "key": "2", "label": "2", "badge_label": "2", "badge_color": "#A855F7" }
          ]
        }
      },
      "parameters": {
        "clock": { "type": "number", "label": "Clock", "default": 100.0, "min": 1.0, "max": 250.0, "unit": "%" },
        "somersloops": { "type": "enum", "label": "Somersloops", "option_set": "sloops", "default": "0" }
      },
      "resources": [
        { "id": "ore", "name": "Iron Ore" },
        { "id": "water", "name": "Water" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "profiles": {
        "refinery": {
          "params": ["clock", "somersloops"],
          "node_view": {
            "header_badges": [
              { "expr": "param.clock", "format": "%.4g%%", "visible_if": "param.clock != 100" },
              { "param": "somersloops", "visible_if": "param.somersloops != '0'" },
              { "expr": "'Shards x3'", "visible_if": "param.clock > 200" },
              { "expr": "'Boosted'", "visible_if": "param.clock > 200" }
            ],
            "rows": []
          }
        }
      },
      "machines": [
        { "id": "ref", "name": "Refinery", "profile": "refinery" }
      ],
      "recipes": [
        { "id": "pure_iron", "name": "Alternate: Pure Iron Ingot", "time": 1.0, "machines": ["ref"],
          "in": [["ore", 1.0], ["water", 1.0]], "out": [["ingot", 2.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph graph(pkg);
    const uint64_t nid = graph.addNode("Alternate: Pure Iron Ingot", "pure_iron", "ref");
    ASSERT_NE(nid, static_cast<uint64_t>(-1));

    // Default params (0 visible header badges): higher-res 176 px Default card with slim 20 px header
    const Node* node = graph.getNode(nid);
    const gamedata::NodeEval* evalNoBadges = graph.getNodeEval(nid);
    const NodeLayout layNoBadges = computeNodeLayout(*node, pkg, NodeDensity::Default, evalNoBadges);
    const NodeLayout layMin = computeNodeLayout(*node, pkg, NodeDensity::Minimal, evalNoBadges);
    EXPECT_FLOAT_EQ(layNoBadges.size.x, 176.0f);
    EXPECT_FLOAT_EQ(layNoBadges.headerRect.height(), NodeLayoutMetrics::kHeaderHeight);
    EXPECT_LT(layMin.size.x, layNoBadges.size.x);

    // 1 badge (somersloop), 2 badges across integer/fractional clock speeds, and 4 badges
    // must NEVER change either card width (176 px) OR card height (single slim 20 px header)!
    ASSERT_TRUE(graph.setNodeParam(nid, "somersloops", gamedata::ParamValue::string("2")));
    const NodeLayout layOneBadge = computeNodeLayout(
        *node, pkg, NodeDensity::Default, graph.getNodeEval(nid));
    EXPECT_FLOAT_EQ(layOneBadge.size.x, layNoBadges.size.x);
    EXPECT_FLOAT_EQ(layOneBadge.size.y, layNoBadges.size.y);

    for (double clockVal : {101.0, 101.2, 101.25, 150.1234, 224.1, 250.0}) {
        ASSERT_TRUE(graph.setNodeParam(nid, "clock", gamedata::ParamValue::number(clockVal)));
        const gamedata::NodeEval* evalCur = graph.getNodeEval(nid);
        const gamedata::EvaluatedNodeView nvCur = gamedata::evaluateNodeView(
            pkg, node->machine_key, node->selected_recipe_key, *evalCur);
        ASSERT_GE(nvCur.header_badges.size(), 2u);
        const NodeLayout layPre = computeNodeLayout(*node, pkg, NodeDensity::Default, evalCur, &nvCur);
        const NodeLayout layNoPre = computeNodeLayout(*node, pkg, NodeDensity::Default, evalCur);
        EXPECT_FLOAT_EQ(layPre.size.x, layNoBadges.size.x) << "clock=" << clockVal;
        EXPECT_FLOAT_EQ(layNoPre.size.x, layNoBadges.size.x) << "clock=" << clockVal;
        EXPECT_FLOAT_EQ(layPre.size.y, layNoBadges.size.y) << "clock=" << clockVal;
        EXPECT_FLOAT_EQ(layNoPre.size.y, layNoBadges.size.y) << "clock=" << clockVal;
    }

    const gamedata::NodeEval* evalFourBadges = graph.getNodeEval(nid);
    const gamedata::EvaluatedNodeView nvFour = gamedata::evaluateNodeView(
        pkg, node->machine_key, node->selected_recipe_key, *evalFourBadges);
    ASSERT_EQ(nvFour.header_badges.size(), 4u);
    const NodeLayout layFourDefault = computeNodeLayout(*node, pkg, NodeDensity::Default, evalFourBadges, &nvFour);
    const NodeLayout layFourDetailed = computeNodeLayout(*node, pkg, NodeDensity::Detailed, evalFourBadges, &nvFour);
    EXPECT_FLOAT_EQ(layFourDefault.size.x, layNoBadges.size.x);
    EXPECT_FLOAT_EQ(layFourDefault.size.y, layNoBadges.size.y);
    EXPECT_LT(layFourDefault.size.x, layFourDetailed.size.x);
}
