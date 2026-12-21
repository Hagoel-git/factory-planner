#include <gtest/gtest.h>

#include <absl/log/log.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/data/GameDataLoader.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/GraphLayout.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/SubgraphView.h"
#include "core/graph/WireGeometry.h"

namespace {

gamedata::GamePackage makeLayoutTestPackage() {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "layout_test", "name": "Layout Test Pack" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "r0", "name": "Res 0" },
        { "id": "r1", "name": "Res 1" },
        { "id": "r2", "name": "Res 2" },
        { "id": "r3", "name": "Res 3" },
        { "id": "r4", "name": "Res 4" },
        { "id": "r5", "name": "Res 5" },
        { "id": "r6", "name": "Res 6" },
        { "id": "r7", "name": "Res 7" },
        { "id": "cat", "name": "Catalyst" }
      ],
      "metrics": {
        "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "display": ["totals", "body"] }
      },
      "profiles": {
        "powered": {
          "metrics": { "power": { "value": "node.machines * 4.0" } }
        }
      },
      "machines": [
        { "id": "m", "name": "Machine", "profile": "powered" }
      ],
      "recipes": [
        { "id": "src0", "name": "Src 0", "time": 1.0, "machines": ["m"], "in": [], "out": [["r0", 10.0]] },
        { "id": "src1", "name": "Src 1", "time": 1.0, "machines": ["m"], "in": [], "out": [["r1", 10.0]] },
        { "id": "p01", "name": "Step 0->1", "time": 1.0, "machines": ["m"], "in": [["r0", 10.0]], "out": [["r1", 10.0]] },
        { "id": "p12", "name": "Step 1->2", "time": 1.0, "machines": ["m"], "in": [["r1", 10.0]], "out": [["r2", 10.0]] },
        { "id": "p23", "name": "Step 2->3", "time": 1.0, "machines": ["m"], "in": [["r2", 10.0]], "out": [["r3", 10.0]] },
        { "id": "p34", "name": "Step 3->4", "time": 1.0, "machines": ["m"], "in": [["r3", 10.0]], "out": [["r4", 10.0]] },
        { "id": "join02", "name": "Join 0+2->3", "time": 1.0, "machines": ["m"],
          "in": [["r0", 5.0], ["r2", 10.0]], "out": [["r3", 10.0]] },
        { "id": "split0", "name": "Split 0->1+2", "time": 1.0, "machines": ["m"],
          "in": [["r0", 10.0]], "out": [["r1", 5.0], ["r2", 5.0]] },
        { "id": "kovarex", "name": "Kovarex Loop", "time": 1.0, "machines": ["m"],
          "in": [["r0", 2.0], ["cat", 40.0]], "out": [["r1", 1.0], ["cat", 41.0]] },
        { "id": "cat_use", "name": "Use Catalyst", "time": 1.0, "machines": ["m"],
          "in": [["r0", 10.0], ["cat", 1.0]], "out": [["r1", 10.0], ["r2", 1.0]] },
        { "id": "cat_regen", "name": "Regen Catalyst", "time": 1.0, "machines": ["m"],
          "in": [["r1", 10.0], ["r2", 1.0]], "out": [["r3", 10.0], ["cat", 1.0]] },
        { "id": "tall_prod", "name": "Tall Producer", "time": 1.0, "machines": ["m"],
          "in": [["r0", 1.0]],
          "out": [["r0", 1.0], ["r1", 1.0], ["r2", 1.0], ["r3", 1.0],
                  ["r4", 1.0], ["r5", 1.0], ["r6", 1.0], ["r7", 1.0]] },
        { "id": "tall_cons", "name": "Tall Consumer", "time": 1.0, "machines": ["m"],
          "in": [["r0", 1.0], ["r1", 1.0], ["r2", 1.0], ["r3", 1.0],
                 ["r4", 1.0], ["r5", 1.0], ["r6", 1.0], ["r7", 1.0]],
          "out": [["cat", 1.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    const bool ok = gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report);
    EXPECT_TRUE(ok) << (report.errors.empty() ? "" : report.errors.front().formatted);
    return pkg;
}

std::unordered_map<LayoutItemKey, Vec2> toPosMap(const AutoLayoutResult& res) {
    std::unordered_map<LayoutItemKey, Vec2> out;
    for (const auto& [k, p] : res.item_positions) {
        out[k] = p;
    }
    return out;
}

std::unordered_map<uint64_t, std::vector<Vec2>> toConnWpMap(const AutoLayoutResult& res) {
    std::unordered_map<uint64_t, std::vector<Vec2>> out;
    for (const auto& [k, wps] : res.edge_waypoints) {
        if (!k.is_crossing) {
            out[k.connection_id] = wps;
        }
    }
    return out;
}

bool rectsOverlapStrict(const Rect& a, const Rect& b, float eps = 1e-3f) {
    return a.min.x + eps < b.max.x && a.max.x - eps > b.min.x &&
           a.min.y + eps < b.max.y && a.max.y - eps > b.min.y;
}

void assertZeroPairwiseOverlap(
    const std::vector<LayoutNode>& nodes,
    const AutoLayoutResult& res,
    float minGapY = 0.0f) {
    const auto posMap = toPosMap(res);
    std::vector<Rect> rects;
    rects.reserve(nodes.size());
    for (const auto& n : nodes) {
        auto it = posMap.find(n.key);
        const Vec2 p = (it != posMap.end()) ? it->second : n.initial_pos;
        rects.emplace_back(p.x, p.y, p.x + n.size.x, p.y + n.size.y);
    }
    for (size_t i = 0; i < rects.size(); ++i) {
        for (size_t j = i + 1; j < rects.size(); ++j) {
            EXPECT_FALSE(rectsOverlapStrict(rects[i], rects[j]))
                << "Overlap between item " << i << " and " << j
                << " (" << rects[i].min.x << "," << rects[i].min.y << ")-(" << rects[i].max.x << "," << rects[i].max.y << ")"
                << " vs (" << rects[j].min.x << "," << rects[j].min.y << ")-(" << rects[j].max.x << "," << rects[j].max.y << ")";
            if (minGapY > 0.0f &&
                rects[i].min.x + 1.0f < rects[j].max.x && rects[i].max.x - 1.0f > rects[j].min.x) {
                const float vGap = std::max(rects[j].min.y - rects[i].max.y, rects[i].min.y - rects[j].max.y);
                EXPECT_GE(vGap + 0.5f, minGapY) << "Insufficient vertical gap between same-column items " << i << " and " << j;
            }
        }
    }
}

void assertNoWireClipsNonEndpointNodes(
    const std::vector<LayoutNode>& nodes,
    const std::vector<LayoutEdge>& edges,
    const AutoLayoutResult& res,
    LinkStyle style) {
    const auto posMap = toPosMap(res);
    const auto wpMap = toConnWpMap(res);

    std::vector<Rect> boxes(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
        auto it = posMap.find(nodes[i].key);
        const Vec2 p = (it != posMap.end()) ? it->second : nodes[i].initial_pos;
        boxes[i] = Rect{p.x, p.y, p.x + nodes[i].size.x, p.y + nodes[i].size.y};
    }

    for (const auto& e : edges) {
        const Rect& fromBox = boxes[e.from_node];
        const Rect& toBox = boxes[e.to_node];
        const Vec2 start{fromBox.max.x, fromBox.min.y + e.from_pin_local_y};
        const Vec2 end{toBox.min.x, toBox.min.y + e.to_pin_local_y};
        std::vector<Vec2> wps;
        if (auto it = wpMap.find(e.key.connection_id); it != wpMap.end()) {
            wps = it->second;
        }
        const WirePath path = wire_geom::computeWirePath(
            start, end, Vec2{1.0f, 0.0f}, Vec2{-1.0f, 0.0f}, wps, style);
        for (size_t ni = 0; ni < boxes.size(); ++ni) {
            if (ni == e.from_node || ni == e.to_node) continue;
            for (size_t seg = 0; seg + 1 < path.polyline.size(); ++seg) {
                EXPECT_FALSE(wire_geom::segmentIntersectsRect(
                    path.polyline[seg], path.polyline[seg + 1], boxes[ni]))
                    << "Wire " << e.key.connection_id << " (" << e.from_node << "->" << e.to_node
                    << ") in style " << static_cast<int>(style) << " intersects non-endpoint node " << ni;
            }
        }
    }
}

} // namespace

TEST(GraphLayoutTest, CycleHandling_TwoCycleThreeCycleAndSelfLoop) {
    const auto pkg = makeLayoutTestPackage();
    FactoryGraph g(pkg);

    // 1. Self-loop (Kovarex)
    const uint64_t kov = g.addNode("Kovarex", "kovarex");
    const Port* catOut = g.getPortBySlot(kov, "out:1");
    const Port* catIn = g.getPortBySlot(kov, "in:1");
    ASSERT_NE(catOut, nullptr);
    ASSERT_NE(catIn, nullptr);
    const uint64_t selfConn = g.addConnection(catOut->id, catIn->id);
    ASSERT_NE(selfConn, static_cast<uint64_t>(-1));

    AutoLayoutOptions opts;
    opts.preserve_centroid = false;
    const AutoLayoutResult res = computeGraphAutoLayout(g, nullptr, opts);
    ASSERT_EQ(res.item_positions.size(), 1u);
    const auto wpMap = toConnWpMap(res);
    ASSERT_EQ(wpMap.count(selfConn), 1u);
    ASSERT_EQ(wpMap.at(selfConn).size(), 2u);

    const Vec2 nodePos = res.item_positions[0].second;
    // Self-loop routes cleanly above node header (>= 28px clearance)
    EXPECT_LE(wpMap.at(selfConn)[0].y, nodePos.y - 27.5f);
    EXPECT_LE(wpMap.at(selfConn)[1].y, nodePos.y - 27.5f);
    EXPECT_GT(wpMap.at(selfConn)[0].x, nodePos.x);
    EXPECT_LT(wpMap.at(selfConn)[1].x, nodePos.x);

    // 2. 3-cycle + 2-cycle abstract check
    std::vector<LayoutNode> nodes(3);
    for (uint32_t i = 0; i < 3; ++i) {
        nodes[i].index = i;
        nodes[i].key = LayoutItemKey{LayoutItemKind::RealNode, i + 1};
        nodes[i].size = Vec2{160.0f, 80.0f};
    }
    std::vector<LayoutEdge> edges(3);
    for (uint32_t i = 0; i < 3; ++i) {
        edges[i].index = i;
        edges[i].key.connection_id = i + 1;
        edges[i].from_node = i;
        edges[i].to_node = (i + 1) % 3;
        edges[i].from_pin_local_y = 40.0f;
        edges[i].to_pin_local_y = 40.0f;
        edges[i].solved_flow = (i == 2) ? 1.0 : 100.0;
    }
    const AutoLayoutResult cycRes = computeAbstractAutoLayout(nodes, edges, opts);
    EXPECT_EQ(cycRes.reversed_edge_count, 1u);
    assertZeroPairwiseOverlap(nodes, cycRes, opts.node_gap_y);
    for (LinkStyle st : {LinkStyle::Bezier, LinkStyle::Straight, LinkStyle::RightAngle}) {
        assertNoWireClipsNonEndpointNodes(nodes, edges, cycRes, st);
    }
}

TEST(GraphLayoutTest, CycleHandling_FlowWeightedCatalystReturnReversesReturnNotSpine) {
    const auto pkg = makeLayoutTestPackage();
    FactoryGraph g(pkg);

    // Source -> UseCatalyst (high flow r1=10) -> RegenCatalyst -> Sink
    // with small return loop (cat=1) from RegenCatalyst back to UseCatalyst.
    const uint64_t src = g.addNode("Src", "src0");
    const uint64_t useCat = g.addNode("UseCat", "cat_use");
    const uint64_t regen = g.addNode("Regen", "cat_regen");
    const uint64_t snk = g.addVirtualNode(NodeKind::ResourceSink, "r3", "Out");

    ASSERT_NE(g.addConnection(g.getPortBySlot(src, "out:0")->id, g.getPortBySlot(useCat, "in:0")->id), static_cast<uint64_t>(-1));
    const uint64_t fwdMain = g.addConnection(g.getPortBySlot(useCat, "out:0")->id, g.getPortBySlot(regen, "in:0")->id);
    const uint64_t fwdByprod = g.addConnection(g.getPortBySlot(useCat, "out:1")->id, g.getPortBySlot(regen, "in:1")->id);
    const uint64_t retCat = g.addConnection(g.getPortBySlot(regen, "out:1")->id, g.getPortBySlot(useCat, "in:1")->id);
    ASSERT_NE(g.addConnection(g.getPortBySlot(regen, "out:0")->id, g.getPortBySlot(snk, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(fwdMain, static_cast<uint64_t>(-1));
    ASSERT_NE(fwdByprod, static_cast<uint64_t>(-1));
    ASSERT_NE(retCat, static_cast<uint64_t>(-1));

    g.setPortConstraint(g.getPortBySlot(snk, "in:0")->id, 10.0, ConstraintMode::TARGET);
    FactorySolver solver;
    EXPECT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

    AutoLayoutOptions opts;
    opts.preserve_centroid = false;
    const AutoLayoutResult res = computeGraphAutoLayout(g, &solver, opts);
    const auto pos = toPosMap(res);
    const auto wps = toConnWpMap(res);

    // Main forward spine MUST flow strictly left-to-right: Src < UseCat < Regen < Sink
    EXPECT_LT(pos.at({LayoutItemKind::RealNode, src}).x, pos.at({LayoutItemKind::RealNode, useCat}).x);
    EXPECT_LT(pos.at({LayoutItemKind::RealNode, useCat}).x, pos.at({LayoutItemKind::RealNode, regen}).x);
    EXPECT_LT(pos.at({LayoutItemKind::RealNode, regen}).x, pos.at({LayoutItemKind::RealNode, snk}).x);

    // Exactly the 1 return catalyst edge is reversed, emitting 2 clean return waypoints
    EXPECT_EQ(res.reversed_edge_count, 1u);
    ASSERT_EQ(wps.at(retCat).size(), 2u);
    EXPECT_TRUE(wps.at(fwdMain).empty());

    // Platinum-line topology: a raw-input entry node (Entry) fed by a ResourceSource that outputs
    // to a 2-branch processing chain (Mid -> BranchA, BranchB) which BOTH recycle back into Entry.
    // Even though Entry has 2 incoming recycle wires and only 1 outgoing wire inside the SCC,
    // Entry (and its raw import) must stay on the LEFT side, reversing the 2 recycle arcs!
    {
        std::vector<LayoutNode> nodes(5);
        nodes[0] = LayoutNode{0, {LayoutItemKind::RealNode, 1}, {0, 0}, {164, 36}, true, false, false, /*is_source_affinity=*/true};
        nodes[1] = LayoutNode{1, {LayoutItemKind::RealNode, 2}, {0, 0}, {176, 96}}; // Entry (raw-fed)
        nodes[2] = LayoutNode{2, {LayoutItemKind::RealNode, 3}, {0, 0}, {176, 96}}; // Mid (fans out)
        nodes[3] = LayoutNode{3, {LayoutItemKind::RealNode, 4}, {0, 0}, {176, 96}}; // BranchA (recycles to Entry)
        nodes[4] = LayoutNode{4, {LayoutItemKind::RealNode, 5}, {0, 0}, {176, 96}}; // BranchB (recycles to Entry)

        std::vector<LayoutEdge> edges;
        edges.push_back(LayoutEdge{0, {false, 1, {}}, 0, 1, 18, 30, 0, 0, 1, 2, 10.0, true});
        edges.push_back(LayoutEdge{1, {false, 2, {}}, 1, 2, 48, 48, 0, 0, 1, 1, 10.0, true});
        edges.push_back(LayoutEdge{2, {false, 3, {}}, 2, 3, 30, 48, 0, 0, 2, 1, 5.0, true});
        edges.push_back(LayoutEdge{3, {false, 4, {}}, 2, 4, 66, 48, 1, 0, 2, 1, 5.0, true});
        edges.push_back(LayoutEdge{4, {false, 5, {}}, 3, 1, 48, 66, 0, 1, 1, 2, 1.0, true}); // Recycle A -> Entry
        edges.push_back(LayoutEdge{5, {false, 6, {}}, 4, 1, 48, 66, 0, 1, 1, 2, 1.0, true}); // Recycle B -> Entry

        const AutoLayoutResult platRes = computeAbstractAutoLayout(nodes, edges, opts);
        const auto pMap = toPosMap(platRes);
        EXPECT_LT(pMap.at(nodes[0].key).x, pMap.at(nodes[1].key).x); // Raw Import left of Entry
        EXPECT_LT(pMap.at(nodes[1].key).x, pMap.at(nodes[2].key).x); // Entry left of Mid
        EXPECT_LT(pMap.at(nodes[2].key).x, pMap.at(nodes[3].key).x); // Mid left of BranchA
        EXPECT_LT(pMap.at(nodes[2].key).x, pMap.at(nodes[4].key).x); // Mid left of BranchB
    }

    // GTNH Platinum Line topology: ONE constrained main input (Platinum Metallic Powder [T])
    // plus unconstrained reagent/makeup imports (Chlorine, Hydrogen, Nitrogen, Oxygen, Water)
    // feeding recycled reagent loops (Hydrochloric Acid, Ammonia -> Ammonium Chloride, Nitric Acid).
    // Only the constrained main input anchors the left entry (Platinum Residue Dust); unconstrained
    // makeup imports must NOT yank Hydrochloric Acid or Nitric Acid ahead of their upstream producers.
    {
        enum Idx : uint32_t {
            kPlatSrc = 0, // Constrained main input [T]
            kPRD,         // Platinum Residue Dust (main entry)
            kPSD,         // Platinum Salt Dust
            kRPSD,        // Refined Platinum Salt Dust
            kPlatMetA,    // Platinum Metallic Powder (4501K)
            kPlatMetB,    // Platinum Metallic Powder (1801K)
            kPD,          // Platinum Dust
            kCD,          // Calcium Dust
            kHCl,         // Hydrochloric Acid (recycles Cl from PlatMetA/B/CD + makeup H/Cl)
            kAC,          // Ammonium Chloride (HCl + Ammonia -> PSD)
            kNA,          // Nitric Acid (PSD + O + H2O -> NAC)
            kNAC,         // Nitric Acid Cell
            kEC,          // Empty Cell (PSD + NAC -> PRD Aqua Regia + NAC)
            kAmmonia,     // Ammonia (N + H -> AC)
            kChlorineSrc, // Unconstrained makeup
            kHydrogenSrc, // Unconstrained makeup
            kNitrogenSrc, // Unconstrained makeup
            kOxygenSrc,   // Unconstrained makeup
            kWaterSrc,    // Unconstrained makeup
            kCount
        };
        std::vector<LayoutNode> nodes(kCount);
        for (uint32_t i = 0; i < kCount; ++i) {
            nodes[i].index = i;
            nodes[i].key = LayoutItemKey{LayoutItemKind::RealNode, 100 + i};
            nodes[i].size = (i == kPlatSrc || i >= kChlorineSrc) ? Vec2{164, 36} : Vec2{176, 96};
        }
        nodes[kPlatSrc].is_source_affinity = true;
        nodes[kPlatSrc].is_constrained_source = true;
        for (uint32_t s : {kChlorineSrc, kHydrogenSrc, kNitrogenSrc, kOxygenSrc, kWaterSrc}) {
            nodes[s].is_source_affinity = true;
            nodes[s].is_constrained_source = false;
        }

        std::vector<LayoutEdge> edges;
        auto addE = [&](uint32_t u, uint32_t v, double flow) {
            const uint32_t idx = static_cast<uint32_t>(edges.size());
            edges.push_back(LayoutEdge{idx, {false, 200 + idx, {}}, u, v, 18.0f, 30.0f, 0, 0, 1, 1, flow, true});
        };
        // Main constrained input & spine
        addE(kPlatSrc, kPRD, 0.19);
        addE(kPRD, kPSD, 2500.0);
        addE(kPSD, kRPSD, 1.11);
        addE(kRPSD, kPlatMetA, 0.09);
        addE(kRPSD, kPlatMetB, 0.17);
        addE(kPlatMetA, kPRD, 0.09);     // Recycle to PRD
        addE(kPlatMetB, kPRD, 0.17);     // Recycle to PRD
        addE(kPSD, kPD, 0.28);
        addE(kPD, kCD, 0.21);
        // Chlorine / HCl / Ammonium Chloride recycle loop + unconstrained makeup
        addE(kPlatMetA, kHCl, 77.33);
        addE(kPlatMetB, kHCl, 14.50);
        addE(kCD, kHCl, 138.89);
        addE(kChlorineSrc, kHCl, 19.28);
        addE(kHydrogenSrc, kHCl, 250.0);
        addE(kNitrogenSrc, kAmmonia, 250.0);
        addE(kHydrogenSrc, kAmmonia, 750.0);
        addE(kAmmonia, kAC, 250.0);
        addE(kHCl, kAC, 250.0);
        addE(kAC, kPSD, 250.0);          // Single return wire to PSD
        // Nitric Acid / Aqua Regia loop + unconstrained O/H2O
        addE(kPSD, kNA, 625.0);
        addE(kOxygenSrc, kNA, 312.5);
        addE(kWaterSrc, kNA, 312.5);
        addE(kNA, kNAC, 625.0);
        addE(kNAC, kEC, 0.62);
        addE(kEC, kNAC, 0.62);
        addE(kPSD, kEC, 1875.0);
        addE(kEC, kPRD, 2500.0);         // Aqua Regia return to PRD

        const AutoLayoutResult gtnhRes = computeAbstractAutoLayout(nodes, edges, opts);
        const auto gPos = toPosMap(gtnhRes);
        // Constrained main input anchors the far left of the production spine
        EXPECT_LT(gPos.at(nodes[kPlatSrc].key).x, gPos.at(nodes[kPRD].key).x);
        EXPECT_LT(gPos.at(nodes[kPRD].key).x, gPos.at(nodes[kPSD].key).x);
        EXPECT_LT(gPos.at(nodes[kPSD].key).x, gPos.at(nodes[kRPSD].key).x);
        EXPECT_LT(gPos.at(nodes[kRPSD].key).x, gPos.at(nodes[kPlatMetA].key).x);
        // Unconstrained makeup inputs must NOT pull HCl or Nitric Acid left of their upstream producers
        EXPECT_LT(gPos.at(nodes[kPlatMetA].key).x, gPos.at(nodes[kHCl].key).x);
        EXPECT_LT(gPos.at(nodes[kCD].key).x, gPos.at(nodes[kHCl].key).x);
        EXPECT_LT(gPos.at(nodes[kPSD].key).x, gPos.at(nodes[kNA].key).x);
        // Only the 5 natural recycle arcs reverse (not the 3 HCl inputs + PSD->NA)
        EXPECT_LE(gtnhRes.reversed_edge_count, 5u);
        assertZeroPairwiseOverlap(nodes, gtnhRes, opts.node_gap_y);
        for (LinkStyle st : {LinkStyle::Bezier, LinkStyle::Straight, LinkStyle::RightAngle}) {
            assertNoWireClipsNonEndpointNodes(nodes, edges, gtnhRes, st);
        }
    }
}

TEST(GraphLayoutTest, LayerAssignment_NetworkSimplexOptimalSpanAndTerminalAdjacency) {
    const auto pkg = makeLayoutTestPackage();
    FactoryGraph g(pkg);

    // Deep chain: N0(src0) -> N1(p01) -> N2(p12) -> N3(join02: takes r0 + r2 -> r3)
    // Plus a virtual ResourceSource(r0) feeding ONLY N3 directly!
    // Network Simplex must place virtual ResourceSource(r0) at layer(N3)-1 (adjacent to N3), NOT stranded at layer 0!
    const uint64_t n0 = g.addNode("N0", "src0");
    const uint64_t n1 = g.addNode("N1", "p01");
    const uint64_t n2 = g.addNode("N2", "p12");
    const uint64_t n3 = g.addNode("N3", "join02");
    const uint64_t deepImport = g.addVirtualNode(NodeKind::ResourceSource, "r0", "Late Import");

    ASSERT_NE(g.addConnection(g.getPortBySlot(n0, "out:0")->id, g.getPortBySlot(n1, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getPortBySlot(n1, "out:0")->id, g.getPortBySlot(n2, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getPortBySlot(n2, "out:0")->id, g.getPortBySlot(n3, "in:1")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getPortBySlot(deepImport, "out:0")->id, g.getPortBySlot(n3, "in:0")->id), static_cast<uint64_t>(-1));

    AutoLayoutOptions opts;
    opts.preserve_centroid = false;
    const AutoLayoutResult res = computeGraphAutoLayout(g, nullptr, opts);
    const auto pos = toPosMap(res);

    const float xN0 = pos.at({LayoutItemKind::RealNode, n0}).x;
    const float xN1 = pos.at({LayoutItemKind::RealNode, n1}).x;
    const float xN2 = pos.at({LayoutItemKind::RealNode, n2}).x;
    const float xN3 = pos.at({LayoutItemKind::RealNode, n3}).x;
    const float xImp = pos.at({LayoutItemKind::RealNode, deepImport}).x;

    EXPECT_LT(xN0, xN1);
    EXPECT_LT(xN1, xN2);
    EXPECT_LT(xN2, xN3);
    // Late Import sits in the same layer as N2 (adjacent to N3), strictly right of N1!
    EXPECT_GT(xImp, xN1);
    EXPECT_LT(xImp, xN3);
}

TEST(GraphLayoutTest, LayerAssignment_BoundaryPortalsPinToLeftAndRightBorders) {
    const auto pkg = makeLayoutTestPackage();
    FactoryGraph g(pkg);

    // Root: Src -> [Subgraph: N1 -> N2, plus N3(src1) -> N4(p12) disconnected inside] -> Out
    const uint64_t extSrc = g.addNode("ExtSrc", "src0");
    const uint64_t sgId = g.addSubgraph("Inner", kRootSubgraphId);
    const uint64_t n1 = g.addNode("N1", "p01");
    const uint64_t n2 = g.addNode("N2", "p12");
    const uint64_t n3 = g.addNode("N3", "p23");
    const uint64_t extOut = g.addVirtualNode(NodeKind::ResourceSink, "r3", "ExtOut");

    ASSERT_TRUE(g.setNodeSubgraph(n1, sgId));
    ASSERT_TRUE(g.setNodeSubgraph(n2, sgId));
    ASSERT_TRUE(g.setNodeSubgraph(n3, sgId));

    const uint64_t extSrcOut = g.getPortBySlot(extSrc, "out:0")->id;
    const uint64_t extOutIn = g.getPortBySlot(extOut, "in:0")->id;

    // Incoming portal feeds N1; N1 -> N2 -> N3 -> outgoing portal
    ASSERT_NE(g.addConnection(extSrcOut, g.getPortBySlot(n1, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getPortBySlot(n1, "out:0")->id, g.getPortBySlot(n2, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getPortBySlot(n2, "out:0")->id, g.getPortBySlot(n3, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getPortBySlot(n3, "out:0")->id, extOutIn), static_cast<uint64_t>(-1));

    AutoLayoutOptions opts;
    opts.preserve_centroid = false;
    const AutoLayoutResult res = computeCanvasAutoLayout(g, nullptr, sgId, {}, opts);
    const auto pos = toPosMap(res);

    const float xInPortal = pos.at({LayoutItemKind::BoundaryPortal, extSrcOut}).x;
    const float xN1 = pos.at({LayoutItemKind::RealNode, n1}).x;
    const float xN2 = pos.at({LayoutItemKind::RealNode, n2}).x;
    const float xN3 = pos.at({LayoutItemKind::RealNode, n3}).x;
    const float xOutPortal = pos.at({LayoutItemKind::BoundaryPortal, extOutIn}).x;

    // Incoming portal is strictly leftmost, outgoing portal strictly rightmost
    EXPECT_LT(xInPortal, xN1);
    EXPECT_LT(xN1, xN2);
    EXPECT_LT(xN2, xN3);
    EXPECT_LT(xN3, xOutPortal);
}

TEST(GraphLayoutTest, CrossingReduction_UntanglesK22ButterflyAndMultiPinOrder) {
    // 1. Swapped K2,2 / butterfly graph: A->D, B->C (placed initially crossed) -> 0 crossings!
    {
        std::vector<LayoutNode> nodes(4);
        nodes[0] = LayoutNode{0, {LayoutItemKind::RealNode, 1}, {0, 0}, {160, 80}};
        nodes[1] = LayoutNode{1, {LayoutItemKind::RealNode, 2}, {0, 200}, {160, 80}};
        nodes[2] = LayoutNode{2, {LayoutItemKind::RealNode, 3}, {300, 0}, {160, 80}};
        nodes[3] = LayoutNode{3, {LayoutItemKind::RealNode, 4}, {300, 200}, {160, 80}};

        std::vector<LayoutEdge> edges(2);
        edges[0] = LayoutEdge{0, {false, 1, {}}, 0, 3, 40.0f, 40.0f, 0, 0, 1, 1, 10.0, true};
        edges[1] = LayoutEdge{1, {false, 2, {}}, 1, 2, 40.0f, 40.0f, 0, 0, 1, 1, 10.0, true};

        AutoLayoutOptions opts;
        opts.preserve_centroid = false;
        const AutoLayoutResult res = computeAbstractAutoLayout(nodes, edges, opts);
        EXPECT_EQ(res.final_crossing_count, 0u);
        const auto pos = toPosMap(res);
        // Either (0 above 1 AND 3 above 2) or (1 above 0 AND 2 above 3)
        const bool left0Top = pos.at(nodes[0].key).y < pos.at(nodes[1].key).y;
        const bool right3Top = pos.at(nodes[3].key).y < pos.at(nodes[2].key).y;
        EXPECT_EQ(left0Top, right3Top);
    }

    // 2. Port-aware crossing reduction: 1 tall 4-output node connected to 4 separate consumer nodes
    // initially placed in reversed Y order -> must reorder consumers to match exact pin order (0 crossings)!
    {
        std::vector<LayoutNode> nodes(5);
        nodes[0] = LayoutNode{0, {LayoutItemKind::RealNode, 10}, {0, 0}, {180, 200}};
        for (uint32_t i = 0; i < 4; ++i) {
            nodes[i + 1] = LayoutNode{
                i + 1, {LayoutItemKind::RealNode, 20 + i},
                {300.0f, static_cast<float>((3 - i) * 100)}, {160, 60}
            };
        }
        std::vector<LayoutEdge> edges(4);
        for (uint32_t i = 0; i < 4; ++i) {
            edges[i] = LayoutEdge{
                i, {false, 100 + i, {}}, 0, i + 1,
                30.0f + static_cast<float>(i) * 40.0f, 30.0f, i, 0, 4, 1, 10.0, true
            };
        }
        AutoLayoutOptions opts;
        opts.preserve_centroid = false;
        const AutoLayoutResult res = computeAbstractAutoLayout(nodes, edges, opts);
        EXPECT_EQ(res.final_crossing_count, 0u);
        const auto pos = toPosMap(res);
        for (uint32_t i = 0; i < 3; ++i) {
            EXPECT_LT(pos.at(nodes[i + 1].key).y, pos.at(nodes[i + 2].key).y);
        }
    }
}

TEST(GraphLayoutTest, RealNodeSizes_ZeroOverlapPinAlignmentOutsideGuttersAndGridSnap) {
    const auto pkg = makeLayoutTestPackage();
    FactoryGraph g(pkg);

    // Heterogeneous mix: compact terminal (36px) -> tall 8-output node -> tall 8-input node -> compact sink
    const uint64_t imp = g.addVirtualNode(NodeKind::ResourceSource, "r0", "Raw 0");
    const uint64_t tallP = g.addNode("TallProd", "tall_prod");
    const uint64_t tallC = g.addNode("TallCons", "tall_cons");
    const uint64_t snk = g.addVirtualNode(NodeKind::ResourceSink, "cat", "Final Cat");
    // Extra sibling nodes stacked in the same column to stress variable-height non-overlap
    const uint64_t sideA = g.addNode("SideA", "p01");
    const uint64_t sideB = g.addNode("SideB", "p12");

    ASSERT_NE(g.addConnection(g.getPortBySlot(imp, "out:0")->id, g.getPortBySlot(tallP, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getPortBySlot(imp, "out:0")->id, g.getPortBySlot(sideA, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getPortBySlot(sideA, "out:0")->id, g.getPortBySlot(sideB, "in:0")->id), static_cast<uint64_t>(-1));
    for (int k = 0; k < 8; ++k) {
        const std::string os = "out:" + std::to_string(k);
        const std::string is = "in:" + std::to_string(k);
        ASSERT_NE(g.addConnection(g.getPortBySlot(tallP, os)->id, g.getPortBySlot(tallC, is)->id), static_cast<uint64_t>(-1));
    }
    ASSERT_NE(g.addConnection(g.getPortBySlot(tallC, "out:0")->id, g.getPortBySlot(snk, "in:0")->id), static_cast<uint64_t>(-1));

    // Check across Minimal, Default, Detailed densities
    for (NodeDensity d : {NodeDensity::Minimal, NodeDensity::Default, NodeDensity::Detailed}) {
        AutoLayoutOptions opts;
        opts.density = d;
        opts.preserve_centroid = false;
        const AutoLayoutResult res = computeGraphAutoLayout(g, nullptr, opts);
        const auto pos = toPosMap(res);

        // Verify zero pairwise overlap using real computed sizes
        std::vector<Rect> rects;
        for (const auto& [key, p] : res.item_positions) {
            const Node* n = g.getNode(key.id);
            ASSERT_NE(n, nullptr);
            const NodeLayout nl = computeNodeLayout(*n, g.getGameData(), d, g.getNodeEval(n->id));
            rects.emplace_back(p.x, p.y, p.x + nl.size.x, p.y + nl.size.y);
        }
        for (size_t i = 0; i < rects.size(); ++i) {
            for (size_t j = i + 1; j < rects.size(); ++j) {
                EXPECT_FALSE(rectsOverlapStrict(rects[i], rects[j])) << "Overlap at density " << static_cast<int>(d);
            }
        }
    }

    // Exact pin-to-pin horizontal alignment on a simple 2-node chain (terminal 36px -> recipe card ~100px)
    {
        FactoryGraph simple(pkg);
        const uint64_t s = simple.addVirtualNode(NodeKind::ResourceSource, "r0", "In");
        const uint64_t m = simple.addNode("Proc", "p01");
        ASSERT_NE(simple.addConnection(simple.getPortBySlot(s, "out:0")->id, simple.getPortBySlot(m, "in:0")->id), static_cast<uint64_t>(-1));

        AutoLayoutOptions opts;
        opts.preserve_centroid = false;
        const AutoLayoutResult res = computeGraphAutoLayout(simple, nullptr, opts);
        const auto pos = toPosMap(res);

        const NodeLayout lS = computeNodeLayout(*simple.getNode(s), simple.getGameData(), opts.density, simple.getNodeEval(s));
        const NodeLayout lM = computeNodeLayout(*simple.getNode(m), simple.getGameData(), opts.density, simple.getNodeEval(m));
        const float pinYS = pos.at({LayoutItemKind::RealNode, s}).y +
                            computePinRowGeometry(lS.outputPinRects[0], false, lS.size.x, false, false).socketCenter.y;
        const float pinYM = pos.at({LayoutItemKind::RealNode, m}).y +
                            computePinRowGeometry(lM.inputPinRects[0], true, lM.size.x, false, false).socketCenter.y;
        EXPECT_NEAR(pinYS, pinYM, 0.01f);

        // Outside label gutter: M has an unconnected output pin (r1), and if we add a downstream node on a second output,
        // check that a layer with an outside label reserves >= kOutsideLabelGutter
        const float horizontalGap = pos.at({LayoutItemKind::RealNode, m}).x -
                                    (pos.at({LayoutItemKind::RealNode, s}).x + lS.size.x);
        EXPECT_GE(horizontalGap + 0.5f, opts.base_layer_gap);
    }

    // Grid snapping: all positions are exact multiples of grid_snap_size with 0 overlaps
    {
        AutoLayoutOptions snapOpts;
        snapOpts.snap_to_grid = true;
        snapOpts.grid_snap_size = 32.0f;
        snapOpts.preserve_centroid = false;
        const AutoLayoutResult res = computeGraphAutoLayout(g, nullptr, snapOpts);
        for (const auto& [key, p] : res.item_positions) {
            EXPECT_NEAR(std::fmod(std::abs(p.x), 32.0f), 0.0f, 1e-3f);
            EXPECT_NEAR(std::fmod(std::abs(p.y), 32.0f), 0.0f, 1e-3f);
        }
        std::vector<Rect> rects;
        for (const auto& [key, p] : res.item_positions) {
            const Node* n = g.getNode(key.id);
            const NodeLayout nl = computeNodeLayout(*n, g.getGameData(), snapOpts.density, g.getNodeEval(n->id));
            rects.emplace_back(p.x, p.y, p.x + nl.size.x, p.y + nl.size.y);
        }
        for (size_t i = 0; i < rects.size(); ++i) {
            for (size_t j = i + 1; j < rects.size(); ++j) {
                EXPECT_FALSE(rectsOverlapStrict(rects[i], rects[j]));
            }
        }
    }
}

TEST(GraphLayoutTest, Waypoints_LongSpanFeedbackRightAngleTracksAndAllStyleWireCollision) {
    // 1. Long-span bypass edge: 0 -> 1 -> 2 -> 3 plus direct long-span 0 -> 3
    // Verify <= 2 simplified waypoints and zero wire-vs-node intersection across ALL 3 LinkStyles!
    {
        std::vector<LayoutNode> nodes(4);
        for (uint32_t i = 0; i < 4; ++i) {
            nodes[i] = LayoutNode{i, {LayoutItemKind::RealNode, i + 1}, {0, 0}, {176, 96}};
        }
        std::vector<LayoutEdge> edges;
        edges.push_back(LayoutEdge{0, {false, 1, {}}, 0, 1, 35.0f, 48.0f, 0, 0, 2, 1, 10.0, true});
        edges.push_back(LayoutEdge{1, {false, 2, {}}, 1, 2, 48.0f, 48.0f, 0, 0, 1, 1, 10.0, true});
        edges.push_back(LayoutEdge{2, {false, 3, {}}, 2, 3, 48.0f, 35.0f, 0, 0, 1, 2, 10.0, true});
        // Long-span edge 0 -> 3 (spans layers 0 -> 3, bypassing nodes 1 and 2!)
        edges.push_back(LayoutEdge{3, {false, 4, {}}, 0, 3, 65.0f, 65.0f, 1, 1, 2, 2, 5.0, true});

        AutoLayoutOptions opts;
        opts.preserve_centroid = false;
        const AutoLayoutResult res = computeAbstractAutoLayout(nodes, edges, opts);
        const auto wps = toConnWpMap(res);
        ASSERT_EQ(wps.count(4), 1u);
        EXPECT_LE(wps.at(4).size(), 2u);

        for (LinkStyle st : {LinkStyle::Bezier, LinkStyle::Straight, LinkStyle::RightAngle}) {
            assertNoWireClipsNonEndpointNodes(nodes, edges, res, st);
        }
    }

    // 2. RightAngle crowded channel: 2 nodes on left feeding 3 nodes on right with overlapping vertical risers
    // -> channel 0 has >= 2 overlapping non-horizontal risers and must assign disjoint track X values!
    {
        std::vector<LayoutNode> nodes(5);
        nodes[0] = LayoutNode{0, {LayoutItemKind::RealNode, 1}, {0, 0}, {176, 80}};
        nodes[1] = LayoutNode{1, {LayoutItemKind::RealNode, 2}, {0, 140}, {176, 80}};
        nodes[2] = LayoutNode{2, {LayoutItemKind::RealNode, 3}, {300, 0}, {176, 80}};
        nodes[3] = LayoutNode{3, {LayoutItemKind::RealNode, 4}, {300, 120}, {176, 80}};
        nodes[4] = LayoutNode{4, {LayoutItemKind::RealNode, 5}, {300, 240}, {176, 80}};
        // Node 0 fans out to 2, 3, and 4; Node 1 fans out to 2 and 4 -> guaranteed >= 2 overlapping sloped wires
        std::vector<LayoutEdge> edges;
        edges.push_back(LayoutEdge{0, {false, 10, {}}, 0, 2, 20.0f, 20.0f, 0, 0, 3, 2, 10.0, true});
        edges.push_back(LayoutEdge{1, {false, 11, {}}, 0, 3, 40.0f, 40.0f, 1, 0, 3, 1, 10.0, true});
        edges.push_back(LayoutEdge{2, {false, 12, {}}, 0, 4, 60.0f, 20.0f, 2, 0, 3, 2, 10.0, true});
        edges.push_back(LayoutEdge{3, {false, 13, {}}, 1, 2, 20.0f, 60.0f, 0, 1, 2, 2, 10.0, true});
        edges.push_back(LayoutEdge{4, {false, 14, {}}, 1, 4, 60.0f, 60.0f, 1, 1, 2, 2, 10.0, true});

        AutoLayoutOptions opts;
        opts.link_style = LinkStyle::RightAngle;
        opts.preserve_centroid = false;
        const AutoLayoutResult res = computeAbstractAutoLayout(nodes, edges, opts);
        const auto wps = toConnWpMap(res);
        // Collect all emitted RightAngle track X values and verify multiple distinct tracks exist
        std::vector<float> trackXs;
        for (const auto& [cid, pts] : wps) {
            if (pts.size() == 1) {
                trackXs.push_back(pts[0].x);
            }
        }
        ASSERT_GE(trackXs.size(), 2u);
        std::sort(trackXs.begin(), trackXs.end());
        EXPECT_GT(trackXs.back() - trackXs.front(), 4.0f);
        assertNoWireClipsNonEndpointNodes(nodes, edges, res, LinkStyle::RightAngle);
    }

    // 3. Style-aware Bezier waypoints: unobstructed multi-layer wire emits 0 waypoints in Bezier,
    //    while RightAngle still emits clean corridor routing waypoints.
    {
        // Top chain: 0 -> 1 -> 2 -> 3; bottom branch: 4 (layer 0) -> 3 (layer 3) with open space below 1 & 2
        std::vector<LayoutNode> nodes(5);
        nodes[0] = LayoutNode{0, {LayoutItemKind::RealNode, 1}, {0, 0}, {176, 80}};
        nodes[1] = LayoutNode{1, {LayoutItemKind::RealNode, 2}, {250, 0}, {176, 80}};
        nodes[2] = LayoutNode{2, {LayoutItemKind::RealNode, 3}, {500, 0}, {176, 80}};
        nodes[3] = LayoutNode{3, {LayoutItemKind::RealNode, 4}, {750, 60}, {176, 80}};
        nodes[4] = LayoutNode{4, {LayoutItemKind::RealNode, 5}, {0, 200}, {176, 80}};
        std::vector<LayoutEdge> edges;
        edges.push_back(LayoutEdge{0, {false, 1, {}}, 0, 1, 40, 40, 0, 0, 1, 1, 10, true});
        edges.push_back(LayoutEdge{1, {false, 2, {}}, 1, 2, 40, 40, 0, 0, 1, 1, 10, true});
        edges.push_back(LayoutEdge{2, {false, 3, {}}, 2, 3, 40, 20, 0, 0, 1, 2, 10, true});
        edges.push_back(LayoutEdge{3, {false, 4, {}}, 4, 3, 40, 60, 0, 1, 1, 2, 10, true}); // Unobstructed skip wire!

        AutoLayoutOptions bezOpts;
        bezOpts.link_style = LinkStyle::Bezier;
        bezOpts.preserve_centroid = false;
        const AutoLayoutResult bezRes = computeAbstractAutoLayout(nodes, edges, bezOpts);
        EXPECT_TRUE(toConnWpMap(bezRes).at(4).empty());
        assertNoWireClipsNonEndpointNodes(nodes, edges, bezRes, LinkStyle::Bezier);

        AutoLayoutOptions orthoOpts = bezOpts;
        orthoOpts.link_style = LinkStyle::RightAngle;
        const AutoLayoutResult orthoRes = computeAbstractAutoLayout(nodes, edges, orthoOpts);
        assertNoWireClipsNonEndpointNodes(nodes, edges, orthoRes, LinkStyle::RightAngle);
    }

    // 4. Adaptive column gap: a tall 6-node column with steep vertical drops gets a wider horizontal gap
    //    than a compact 1-node-per-column chain.
    {
        AutoLayoutOptions opts;
        opts.preserve_centroid = false;

        std::vector<LayoutNode> shortNodes = {
            LayoutNode{0, {LayoutItemKind::RealNode, 1}, {0, 0}, {176, 80}},
            LayoutNode{1, {LayoutItemKind::RealNode, 2}, {0, 0}, {176, 80}}
        };
        std::vector<LayoutEdge> shortEdges = {
            LayoutEdge{0, {false, 1, {}}, 0, 1, 40, 40, 0, 0, 1, 1, 10, true}
        };
        const AutoLayoutResult shortRes = computeAbstractAutoLayout(shortNodes, shortEdges, opts);
        const auto shortPos = toPosMap(shortRes);
        const float shortGap = shortPos.at(shortNodes[1].key).x - (shortPos.at(shortNodes[0].key).x + 176.0f);

        std::vector<LayoutNode> tallNodes(7);
        tallNodes[0] = LayoutNode{0, {LayoutItemKind::RealNode, 1}, {0, 0}, {176, 80}};
        std::vector<LayoutEdge> tallEdges;
        for (uint32_t i = 0; i < 6; ++i) {
            tallNodes[i + 1] = LayoutNode{i + 1, {LayoutItemKind::RealNode, 10 + i}, {0, 0}, {176, 100}};
            tallEdges.push_back(LayoutEdge{i, {false, 100 + i, {}}, 0, i + 1, 40, 50, 0, 0, 1, 1, 10, true});
        }
        const AutoLayoutResult tallRes = computeAbstractAutoLayout(tallNodes, tallEdges, opts);
        const auto tallPos = toPosMap(tallRes);
        const float tallGap = tallPos.at(tallNodes[1].key).x - (tallPos.at(tallNodes[0].key).x + 176.0f);
        EXPECT_GT(tallGap, shortGap + 40.0f);
    }

    // 5. Local feedback loop below a wide empty vertical gap must hug tightly near its endpoint
    //    nodes rather than arching hundreds of pixels into the midpoint of the empty gap.
    {
        std::vector<LayoutNode> nodes;
        // 0: tall left hub, 1..5: stack of tall nodes in column 1 creating a wide vertical span,
        // 6: top row in column 2, 7 & 8: bottom 2-cycle (BotA <-> BotB) in columns 2 & 3 with
        // hundreds of pixels of open vertical space above them.
        nodes.push_back(LayoutNode{0, {LayoutItemKind::RealNode, 1}, {0, 0}, {176, 96}});
        nodes[0].is_source_affinity = true;
        nodes[0].is_constrained_source = true;
        for (uint32_t i = 1; i <= 5; ++i) {
            nodes.push_back(LayoutNode{i, {LayoutItemKind::RealNode, 1 + i}, {0, 0}, {176, 120}});
        }
        nodes.push_back(LayoutNode{6, {LayoutItemKind::RealNode, 7}, {0, 0}, {176, 96}}); // TopRight
        nodes.push_back(LayoutNode{7, {LayoutItemKind::RealNode, 8}, {0, 0}, {176, 96}}); // BotA
        nodes.push_back(LayoutNode{8, {LayoutItemKind::RealNode, 9}, {0, 0}, {176, 96}}); // BotB
        nodes.push_back(LayoutNode{9, {LayoutItemKind::RealNode, 10}, {0, 0}, {176, 96}}); // TopRight2 (col 3)

        std::vector<LayoutEdge> edges;
        auto addE = [&](uint32_t u, uint32_t v, float fy, float ty, double flow) {
            const uint32_t id = static_cast<uint32_t>(edges.size());
            edges.push_back(LayoutEdge{id, {false, 500 + id, {}}, u, v, fy, ty, 0, 0, 1, 1, flow, true});
        };
        for (uint32_t i = 1; i <= 5; ++i) {
            addE(0, i, 48.0f, 60.0f, 10.0);
        }
        addE(1, 6, 60.0f, 48.0f, 10.0);
        addE(6, 9, 48.0f, 48.0f, 10.0);
        addE(5, 7, 60.0f, 48.0f, 10.0);
        addE(7, 8, 48.0f, 48.0f, 20.0); // Forward BotA -> BotB
        const uint32_t ret1 = static_cast<uint32_t>(edges.size());
        addE(8, 7, 66.0f, 66.0f, 2.0);  // Feedback 1 BotB -> BotA (lower pins)
        const uint32_t ret2 = static_cast<uint32_t>(edges.size());
        addE(8, 7, 78.0f, 78.0f, 2.0);  // Feedback 2 BotB -> BotA (lower pins)

        AutoLayoutOptions opts;
        opts.preserve_centroid = false;
        const AutoLayoutResult res = computeAbstractAutoLayout(nodes, edges, opts);
        const auto pos = toPosMap(res);
        const auto wps = toConnWpMap(res);

        const float botTopY = std::min(pos.at(nodes[7].key).y, pos.at(nodes[8].key).y);
        const float botMaxY = std::max(pos.at(nodes[7].key).y, pos.at(nodes[8].key).y) + 96.0f;
        for (uint32_t eid : {ret1, ret2}) {
            const uint64_t cid = 500 + eid;
            ASSERT_EQ(wps.at(cid).size(), 2u);
            for (const Vec2& p : wps.at(cid)) {
                // Must stay tightly hugged near BotA/BotB (within 110px of card bounds, never 300px+ away!)
                EXPECT_GE(p.y, botTopY - 110.0f);
                EXPECT_LE(p.y, botMaxY + 110.0f);
            }
        }
        for (LinkStyle st : {LinkStyle::Bezier, LinkStyle::Straight, LinkStyle::RightAngle}) {
            assertNoWireClipsNonEndpointNodes(nodes, edges, res, st);
        }
    }
}

TEST(GraphLayoutTest, SelectionMode_PreservesUnselectedItemsGuidesBoundaryAndAvoidsCollision) {
    // 15 nodes: 10 unselected (fixed), 5 selected (movable)
    std::vector<LayoutNode> nodes(15);
    // Left unselected anchors (0..4) at x = -400
    for (uint32_t i = 0; i < 5; ++i) {
        nodes[i] = LayoutNode{i, {LayoutItemKind::RealNode, i + 1},
                              {-400.0f, static_cast<float>(i * 150)}, {160.0f, 80.0f}, false};
    }
    // Selected 5-node subset (5..9) scrambled around (200, 300)
    nodes[5] = LayoutNode{5, {LayoutItemKind::RealNode, 6}, {450.0f, 600.0f}, {160.0f, 80.0f}, true};
    nodes[6] = LayoutNode{6, {LayoutItemKind::RealNode, 7}, {100.0f, 50.0f}, {160.0f, 80.0f}, true};
    nodes[7] = LayoutNode{7, {LayoutItemKind::RealNode, 8}, {250.0f, 400.0f}, {160.0f, 80.0f}, true};
    nodes[8] = LayoutNode{8, {LayoutItemKind::RealNode, 9}, {300.0f, 100.0f}, {160.0f, 80.0f}, true};
    nodes[9] = LayoutNode{9, {LayoutItemKind::RealNode, 10}, {120.0f, 500.0f}, {160.0f, 80.0f}, true};
    // Right unselected anchors (10..14) at x = 900
    for (uint32_t i = 0; i < 5; ++i) {
        nodes[10 + i] = LayoutNode{10 + i, {LayoutItemKind::RealNode, 11 + i},
                                   {900.0f, static_cast<float>(i * 150)}, {160.0f, 80.0f}, false};
    }

    std::vector<LayoutEdge> edges;
    // Internal chain inside selection: 5 -> 6 -> 7 and 8 -> 9
    edges.push_back(LayoutEdge{0, {false, 1, {}}, 5, 6, 40, 40, 0, 0, 1, 1, 10.0, true});
    edges.push_back(LayoutEdge{1, {false, 2, {}}, 6, 7, 40, 40, 0, 0, 1, 1, 10.0, true});
    edges.push_back(LayoutEdge{2, {false, 3, {}}, 8, 9, 40, 40, 0, 0, 1, 1, 10.0, true});
    // Boundary edges with stale waypoints (must be cleared!)
    edges.push_back(LayoutEdge{3, {false, 4, {}}, 0, 5, 40, 40, 0, 0, 1, 1, 10.0, true, /*had_existing_waypoints=*/true});
    edges.push_back(LayoutEdge{4, {false, 5, {}}, 7, 10, 40, 40, 0, 0, 1, 1, 10.0, true, /*had_existing_waypoints=*/true});

    AutoLayoutOptions opts;
    const AutoLayoutResult res = computeAbstractAutoLayout(nodes, edges, opts);
    const auto pos = toPosMap(res);
    const auto wps = toConnWpMap(res);

    // ONLY the 5 selected items appear in item_positions (unselected items are untouched!)
    ASSERT_EQ(res.item_positions.size(), 5u);
    for (uint32_t i = 0; i < 5; ++i) {
        EXPECT_EQ(pos.count(nodes[i].key), 0u);
        EXPECT_EQ(pos.count(nodes[10 + i].key), 0u);
    }

    // Internal chain flows left-to-right: 5 < 6 < 7 and 8 < 9
    EXPECT_LT(pos.at(nodes[5].key).x, pos.at(nodes[6].key).x);
    EXPECT_LT(pos.at(nodes[6].key).x, pos.at(nodes[7].key).x);
    EXPECT_LT(pos.at(nodes[8].key).x, pos.at(nodes[9].key).x);

    // Boundary edges had their stale waypoints cleared
    ASSERT_EQ(wps.count(4), 1u);
    EXPECT_TRUE(wps.at(4).empty());
    ASSERT_EQ(wps.count(5), 1u);
    EXPECT_TRUE(wps.at(5).empty());

    // Zero overlap among all 15 nodes (selected vs selected AND selected vs unselected!)
    assertZeroPairwiseOverlap(nodes, res);
}

TEST(GraphLayoutTest, Subgraphs_RootCardsAndCrossingLinksLayoutCleanly) {
    const auto pkg = makeLayoutTestPackage();
    FactoryGraph g(pkg);

    const uint64_t src = g.addNode("Src", "src0");
    const uint64_t sgA = g.addSubgraph("StageA", kRootSubgraphId, Vec2{500.0f, 300.0f});
    const uint64_t innerA = g.addNode("InnerA", "p01");
    ASSERT_TRUE(g.setNodeSubgraph(innerA, sgA));
    const uint64_t dst = g.addNode("Dst", "p12");

    g.setNodePosition(src, Vec2{800.0f, 0.0f});
    g.setNodePosition(dst, Vec2{-200.0f, 0.0f});

    ASSERT_NE(g.addConnection(g.getPortBySlot(src, "out:0")->id, g.getPortBySlot(innerA, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getPortBySlot(innerA, "out:0")->id, g.getPortBySlot(dst, "in:0")->id), static_cast<uint64_t>(-1));

    AutoLayoutOptions opts;
    opts.preserve_centroid = false;
    const AutoLayoutResult res = computeCanvasAutoLayout(g, nullptr, kRootSubgraphId, {}, opts);
    const auto pos = toPosMap(res);

    ASSERT_EQ(res.item_positions.size(), 3u);
    const float xSrc = pos.at({LayoutItemKind::RealNode, src}).x;
    const float xSg = pos.at({LayoutItemKind::SubgraphCard, sgA}).x;
    const float xDst = pos.at({LayoutItemKind::RealNode, dst}).x;
    EXPECT_LT(xSrc, xSg);
    EXPECT_LT(xSg, xDst);
}

TEST(GraphLayoutTest, DeterminismAnd500NodeScaleStress) {
    // Build a deterministic 500-node, ~1000-edge cyclic graph (20 layers x 25 nodes + forward + skip + back edges)
    constexpr uint32_t kLayers = 20;
    constexpr uint32_t kPerLayer = 25;
    constexpr uint32_t kN = kLayers * kPerLayer;

    std::vector<LayoutNode> nodes(kN);
    for (uint32_t i = 0; i < kN; ++i) {
        nodes[i].index = i;
        nodes[i].key = LayoutItemKey{LayoutItemKind::RealNode, i + 1};
        nodes[i].initial_pos = Vec2{static_cast<float>((i % 7) * 50), static_cast<float>((i % 13) * 40)};
        nodes[i].size = Vec2{176.0f, 96.0f + static_cast<float>((i % 3) * 28)};
    }

    std::vector<LayoutEdge> edges;
    edges.reserve(1100);
    uint64_t connId = 1;
    for (uint32_t l = 0; l + 1 < kLayers; ++l) {
        for (uint32_t k = 0; k < kPerLayer; ++k) {
            const uint32_t u = l * kPerLayer + k;
            const uint32_t v1 = (l + 1) * kPerLayer + ((k * 3 + l) % kPerLayer);
            edges.push_back(LayoutEdge{
                static_cast<uint32_t>(edges.size()), {false, connId++, {}},
                u, v1, 40.0f, 40.0f, 0, 0, 2, 2, 10.0, true
            });
            if ((k % 2) == 0 && l + 2 < kLayers) {
                const uint32_t v2 = (l + 2) * kPerLayer + ((k + 5) % kPerLayer);
                edges.push_back(LayoutEdge{
                    static_cast<uint32_t>(edges.size()), {false, connId++, {}},
                    u, v2, 68.0f, 68.0f, 1, 1, 2, 2, 4.0, true
                });
            }
            // Add periodic feedback cycles (genuine SCC back edges returning along spine k)
            if (k < 4 && l >= 2 && (l % 3) == 0) {
                const uint32_t vBack = (l - 2) * kPerLayer + k;
                edges.push_back(LayoutEdge{
                    static_cast<uint32_t>(edges.size()), {false, connId++, {}},
                    u, vBack, 68.0f, 40.0f, 1, 0, 2, 2, 0.5, true
                });
            }
        }
    }

    AutoLayoutOptions opts;
    opts.preserve_centroid = false;

    const auto t0 = std::chrono::steady_clock::now();
    const AutoLayoutResult res1 = computeAbstractAutoLayout(nodes, edges, opts);
    const auto t1 = std::chrono::steady_clock::now();
    const double elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    LOG(INFO) << "GraphLayout 500-node / " << edges.size() << "-edge cyclic stress: "
              << elapsedMs << " ms (" << res1.layer_count << " layers, "
              << res1.final_crossing_count << " crossings, "
              << res1.reversed_edge_count << " reversed)";

    // Strict non-overlap invariant on all 500 nodes
    ASSERT_EQ(res1.item_positions.size(), kN);
    assertZeroPairwiseOverlap(nodes, res1);

    // Determinism: repeated run and reversed-edge-input run must be bit-identical
    const AutoLayoutResult res2 = computeAbstractAutoLayout(nodes, edges, opts);
    ASSERT_EQ(res1.item_positions.size(), res2.item_positions.size());
    for (size_t i = 0; i < res1.item_positions.size(); ++i) {
        EXPECT_EQ(res1.item_positions[i].first, res2.item_positions[i].first);
        EXPECT_FLOAT_EQ(res1.item_positions[i].second.x, res2.item_positions[i].second.x);
        EXPECT_FLOAT_EQ(res1.item_positions[i].second.y, res2.item_positions[i].second.y);
    }

    std::vector<LayoutEdge> reversedEdges(edges.rbegin(), edges.rend());
    for (uint32_t i = 0; i < reversedEdges.size(); ++i) {
        reversedEdges[i].index = i;
    }
    const AutoLayoutResult res3 = computeAbstractAutoLayout(nodes, reversedEdges, opts);
    ASSERT_EQ(res1.item_positions.size(), res3.item_positions.size());
    for (size_t i = 0; i < res1.item_positions.size(); ++i) {
        EXPECT_EQ(res1.item_positions[i].first, res3.item_positions[i].first);
        EXPECT_FLOAT_EQ(res1.item_positions[i].second.x, res3.item_positions[i].second.x);
        EXPECT_FLOAT_EQ(res1.item_positions[i].second.y, res3.item_positions[i].second.y);
    }

    if (const char* strictPerf = std::getenv("FP_STRICT_PERF"); strictPerf && std::string(strictPerf) == "1") {
        EXPECT_LT(elapsedMs, 50.0);
    }
}
