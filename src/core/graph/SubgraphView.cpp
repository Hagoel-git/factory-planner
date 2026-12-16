#include "core/graph/SubgraphView.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>

#include "common/StringUtils.h"
#include "core/data/NodeEvaluator.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"

namespace {

constexpr float kPortalAutoMarginX = 220.0f;
constexpr float kPortalCardHeight = 30.0f; // Matches NodeLayoutMetrics::kTerminalHeight
constexpr float kPortalDeoverlapStrideY = kPortalCardHeight + 10.0f;
constexpr Vec2 kFallbackNodeSize{140.0f, 70.0f};
constexpr Vec2 kFallbackSubgraphCardSize{160.0f, 80.0f};
constexpr double kRateTieEpsilon = 1e-9;

enum class SubgraphProjKind : uint8_t {
    InActiveSelf,
    UnderChildSubgraph,
    External
};

struct SubgraphProj {
    SubgraphProjKind kind = SubgraphProjKind::External;
    uint64_t child_subgraph_id = kRootSubgraphId;
};

struct ProxyPinBucketKey {
    uint64_t subgraph_id = 0;
    bool is_output = false;
    std::string resource_key;

    bool operator==(const ProxyPinBucketKey&) const = default;
};

struct ProxyPinBucketKeyHash {
    std::size_t operator()(const ProxyPinBucketKey& k) const noexcept {
        auto combine = [](std::size_t& seed, std::size_t h) noexcept {
            seed ^= h + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
        };
        std::size_t seed = std::hash<uint64_t>{}(k.subgraph_id);
        combine(seed, std::hash<bool>{}(k.is_output));
        combine(seed, std::hash<std::string>{}(k.resource_key));
        return seed;
    }
};

struct WireStateAccumulator {
    bool has_ok = false;
    bool has_invalid = false;

    void add(WireState state) {
        if (state == WireState::OK) {
            has_ok = true;
        } else if (state == WireState::INVALID) {
            has_invalid = true;
        }
    }

    WireState resolve() const {
        if (has_ok) return WireState::OK;
        if (has_invalid) return WireState::INVALID;
        return WireState::INACTIVE;
    }
};

bool metricHasTotalsDisplay(const gamedata::MetricDef& mdef) {
    return std::find(mdef.display.begin(), mdef.display.end(),
                     gamedata::MetricDisplayLocation::Totals) != mdef.display.end();
}

std::string resourceDisplayName(const GameData& gd, const std::string& resourceKey) {
    if (const Resource* res = gd.findResource(resourceKey)) {
        if (!res->name.empty()) {
            return res->name;
        }
    }
    return resourceKey;
}

int constraintModePriority(ConstraintMode mode) {
    switch (mode) {
        case ConstraintMode::TARGET: return 3;
        case ConstraintMode::LIMIT:  return 2;
        case ConstraintMode::PUSH:   return 1;
        case ConstraintMode::AUTO:
        default:                     return 0;
    }
}

bool isConnectionConsideredWiredForProxy(const FactoryGraph& graph, const Connection& conn) {
    if (conn.state == WireState::OK) {
        return true;
    }
    if (conn.state == WireState::INVALID) {
        return false;
    }
    // WireState::INACTIVE: treat as wired when disabled solely by muting (muted-card stability rule §3.3).
    const Port* fromPort = graph.getPort(conn.from_port);
    const Port* toPort = graph.getPort(conn.to_port);
    if (!fromPort || !toPort) return false;
    if (!fromPort->active || !toPort->active) return false;
    if (fromPort->resource_key.empty() || fromPort->resource_key != toPort->resource_key) return false;
    const Node* fromNode = graph.getNode(fromPort->node_id);
    const Node* toNode = graph.getNode(toPort->node_id);
    if (!fromNode || !toNode || fromNode->is_unresolved || toNode->is_unresolved) return false;
    return graph.isNodeEffectivelyMuted(fromNode->id) || graph.isNodeEffectivelyMuted(toNode->id);
}

std::string formatPeerRelativeLabel(const FactoryGraph& graph,
                                    uint64_t activeSubgraphId,
                                    uint64_t peerSubgraphId,
                                    const Node& peerNode) {
    const std::string nodeLabel = !peerNode.name.empty()
        ? peerNode.name
        : ("Node #" + std::to_string(peerNode.id));

    const std::vector<uint64_t> activePath = graph.getSubgraphPath(activeSubgraphId);
    const std::vector<uint64_t> peerPath = graph.getSubgraphPath(peerSubgraphId);
    size_t lcaIdx = 0;
    const size_t minLen = std::min(activePath.size(), peerPath.size());
    while (lcaIdx + 1 < minLen && activePath[lcaIdx + 1] == peerPath[lcaIdx + 1]) {
        ++lcaIdx;
    }

    std::string out;
    for (size_t i = lcaIdx + 1; i < peerPath.size(); ++i) {
        const Subgraph* sg = graph.getSubgraph(peerPath[i]);
        if (!sg) continue;
        if (!out.empty()) out += " / ";
        out += sg->name.empty() ? ("Subgraph " + std::to_string(sg->id)) : sg->name;
    }
    if (!out.empty()) {
        out += " / ";
    }
    out += nodeLabel;
    return out;
}

std::string formatRelativeSubgraphPath(const FactoryGraph& graph,
                                       uint64_t baseSubgraphId,
                                       uint64_t targetSubgraphId) {
    if (targetSubgraphId == baseSubgraphId) {
        return {};
    }
    const std::vector<uint64_t> basePath = graph.getSubgraphPath(baseSubgraphId);
    const std::vector<uint64_t> targetPath = graph.getSubgraphPath(targetSubgraphId);
    size_t startIdx = basePath.size();
    if (targetPath.size() <= startIdx) {
        return {};
    }
    for (size_t i = 0; i < basePath.size(); ++i) {
        if (targetPath[i] != basePath[i]) {
            return {};
        }
    }
    std::string out;
    for (size_t i = startIdx; i < targetPath.size(); ++i) {
        const Subgraph* sg = graph.getSubgraph(targetPath[i]);
        if (!sg) continue;
        if (!out.empty()) out += " / ";
        out += sg->name.empty() ? ("Subgraph " + std::to_string(sg->id)) : sg->name;
    }
    return out;
}

bool subgraphExistsOrRoot(const FactoryGraph& g, uint64_t id) {
    return id == kRootSubgraphId || g.getSubgraph(id) != nullptr;
}

} // namespace

SubgraphCanvasView buildSubgraphCanvasView(
    const FactoryGraph& graph,
    const FactorySolver* solver,
    uint64_t activeSubgraphId,
    float portalWidthHint) {
    SubgraphCanvasView view;
    view.active_subgraph_id = activeSubgraphId;

    const Subgraph* activeSg = (activeSubgraphId != kRootSubgraphId)
        ? graph.getSubgraph(activeSubgraphId)
        : nullptr;
    if (activeSubgraphId != kRootSubgraphId && !activeSg) {
        return view;
    }

    const GameData& gameData = graph.getGameData();
    const auto& subgraphs = graph.getSubgraphs();
    const size_t maxDepth = subgraphs.size() + 1;

    // 1. Precompute ancestor projection table O(|S|)
    std::unordered_map<uint64_t, SubgraphProj> sgProj;
    sgProj.reserve(subgraphs.size() + 1);
    sgProj[kRootSubgraphId] = (activeSubgraphId == kRootSubgraphId)
        ? SubgraphProj{SubgraphProjKind::InActiveSelf, kRootSubgraphId}
        : SubgraphProj{SubgraphProjKind::External, kRootSubgraphId};

    std::vector<uint64_t> directChildSgIds;
    for (const Subgraph& sg : subgraphs) {
        if (sg.id == activeSubgraphId) {
            sgProj[sg.id] = SubgraphProj{SubgraphProjKind::InActiveSelf, kRootSubgraphId};
            continue;
        }
        if (sg.parent_id == activeSubgraphId) {
            directChildSgIds.push_back(sg.id);
        }

        uint64_t cur = sg.id;
        SubgraphProj proj{SubgraphProjKind::External, kRootSubgraphId};
        for (size_t step = 0; step < maxDepth; ++step) {
            const Subgraph* curSg = graph.getSubgraph(cur);
            if (!curSg) {
                break;
            }
            if (curSg->parent_id == activeSubgraphId) {
                proj = SubgraphProj{SubgraphProjKind::UnderChildSubgraph, cur};
                break;
            }
            if (curSg->parent_id == kRootSubgraphId) {
                break;
            }
            cur = curSg->parent_id;
        }
        sgProj[sg.id] = proj;
    }

    auto projectSubgraph = [&](uint64_t sgId) -> SubgraphProj {
        auto it = sgProj.find(sgId);
        if (it != sgProj.end()) {
            return it->second;
        }
        return SubgraphProj{SubgraphProjKind::External, kRootSubgraphId};
    };

    std::sort(directChildSgIds.begin(), directChildSgIds.end());
    std::unordered_map<uint64_t, size_t> childSgToCardIdx;
    childSgToCardIdx.reserve(directChildSgIds.size());
    view.subgraph_cards.reserve(directChildSgIds.size());
    for (uint64_t childId : directChildSgIds) {
        childSgToCardIdx[childId] = view.subgraph_cards.size();
        SubgraphCardView card;
        card.subgraph_id = childId;
        card.is_effectively_muted = graph.isSubgraphEffectivelyMuted(childId);
        view.subgraph_cards.push_back(std::move(card));
    }

    // Count nested subgraphs under each direct child subgraph
    for (const Subgraph& sg : subgraphs) {
        const SubgraphProj proj = projectSubgraph(sg.id);
        if (proj.kind == SubgraphProjKind::UnderChildSubgraph && sg.id != proj.child_subgraph_id) {
            auto idxIt = childSgToCardIdx.find(proj.child_subgraph_id);
            if (idxIt != childSgToCardIdx.end()) {
                SubgraphCardView& card = view.subgraph_cards[idxIt->second];
                ++card.total_nested_subgraphs;
                if (sg.parent_id == proj.child_subgraph_id) {
                    ++card.direct_child_subgraphs;
                }
            }
        }
    }

    // Collect direct nodes and group descendant nodes per child subgraph
    std::vector<std::vector<const Node*>> nodesUnderCard(view.subgraph_cards.size());
    for (const Node& node : graph.getNodes()) {
        const SubgraphProj proj = projectSubgraph(node.subgraph_id);
        if (proj.kind == SubgraphProjKind::InActiveSelf) {
            view.direct_node_ids.push_back(node.id);
        } else if (proj.kind == SubgraphProjKind::UnderChildSubgraph) {
            auto idxIt = childSgToCardIdx.find(proj.child_subgraph_id);
            if (idxIt != childSgToCardIdx.end()) {
                nodesUnderCard[idxIt->second].push_back(&node);
            }
        }
    }
    std::sort(view.direct_node_ids.begin(), view.direct_node_ids.end());

    // 2. Connection projection O(|E|)
    std::unordered_set<uint64_t> wiredPorts;
    std::unordered_map<uint64_t, size_t> internalCardConnCountByPort;
    std::unordered_map<ProxyPinBucketKey, ProxyPinView, ProxyPinBucketKeyHash> proxyPinBuckets;
    std::unordered_map<uint64_t, BoundaryPortalView> portalMap;
    std::unordered_map<uint64_t, WireStateAccumulator> portalWireStates;
    std::unordered_map<CrossingWaypointKey, VisualLinkView> visualLinkMap;
    std::unordered_map<CrossingWaypointKey, WireStateAccumulator> visualLinkWireStates;
    std::vector<bool> cardHasInvalidWire(view.subgraph_cards.size(), false);

    // Track connected canvas box rects for deterministic portal auto-placement (Step 5)
    struct ConnectedBoxRef {
        bool is_node = true;
        uint64_t id = 0; // node_id or child_subgraph_id
    };
    std::unordered_map<uint64_t, std::vector<ConnectedBoxRef>> portalConnectedBoxes;

    auto getOrCreateProxyPin = [&](uint64_t childSgId, bool isOutput, const std::string& resourceKey) -> ProxyPinView& {
        ProxyPinBucketKey bkey{childSgId, isOutput, resourceKey};
        auto it = proxyPinBuckets.find(bkey);
        if (it == proxyPinBuckets.end()) {
            ProxyPinView pin;
            pin.subgraph_id = childSgId;
            pin.resource_key = resourceKey;
            pin.is_output = isOutput;
            it = proxyPinBuckets.emplace(std::move(bkey), std::move(pin)).first;
        }
        return it->second;
    };

    for (const Connection& conn : graph.getConnections()) {
        const Port* fromPort = graph.getPort(conn.from_port);
        const Port* toPort = graph.getPort(conn.to_port);
        if (!fromPort || !toPort) continue;
        const Node* fromNode = graph.getNode(fromPort->node_id);
        const Node* toNode = graph.getNode(toPort->node_id);
        if (!fromNode || !toNode) continue;

        if (isConnectionConsideredWiredForProxy(graph, conn)) {
            wiredPorts.insert(fromPort->id);
            wiredPorts.insert(toPort->id);
        }

        const SubgraphProj fromProj = projectSubgraph(fromNode->subgraph_id);
        const SubgraphProj toProj = projectSubgraph(toNode->subgraph_id);

        // Track invalid wires on non-muted nodes inside child subgraphs for health rollup
        if (conn.state == WireState::INVALID &&
            !graph.isNodeEffectivelyMuted(fromNode->id) &&
            !graph.isNodeEffectivelyMuted(toNode->id)) {
            if (fromProj.kind == SubgraphProjKind::UnderChildSubgraph) {
                auto idxIt = childSgToCardIdx.find(fromProj.child_subgraph_id);
                if (idxIt != childSgToCardIdx.end()) {
                    cardHasInvalidWire[idxIt->second] = true;
                }
            }
            if (toProj.kind == SubgraphProjKind::UnderChildSubgraph) {
                auto idxIt = childSgToCardIdx.find(toProj.child_subgraph_id);
                if (idxIt != childSgToCardIdx.end()) {
                    cardHasInvalidWire[idxIt->second] = true;
                }
            }
        }

        // Skip fully external or fully internal-to-same-child-subgraph connections
        if (fromProj.kind == SubgraphProjKind::External && toProj.kind == SubgraphProjKind::External) {
            continue;
        }
        if (fromProj.kind == SubgraphProjKind::UnderChildSubgraph &&
            toProj.kind == SubgraphProjKind::UnderChildSubgraph &&
            fromProj.child_subgraph_id == toProj.child_subgraph_id) {
            if (conn.state != WireState::INVALID) {
                ++internalCardConnCountByPort[fromPort->id];
                ++internalCardConnCountByPort[toPort->id];
            }
            continue;
        }

        // Direct connection on active canvas
        if (fromProj.kind == SubgraphProjKind::InActiveSelf && toProj.kind == SubgraphProjKind::InActiveSelf) {
            view.direct_connection_ids.push_back(conn.id);
            continue;
        }

        // Crossing or portal connection visible on active canvas
        const std::string fromRes = !fromPort->resource_key.empty() ? fromPort->resource_key : conn.resource_key;
        const std::string toRes = !toPort->resource_key.empty() ? toPort->resource_key : conn.resource_key;

        VisualEndpointKey fromEp;
        if (fromProj.kind == SubgraphProjKind::InActiveSelf) {
            fromEp = VisualEndpointKey{VisualEndpointKind::RealPort, fromPort->id, "", true};
        } else if (fromProj.kind == SubgraphProjKind::UnderChildSubgraph) {
            fromEp = VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, fromProj.child_subgraph_id, fromRes, true};
            ProxyPinView& pin = getOrCreateProxyPin(fromProj.child_subgraph_id, true, fromRes);
            pin.has_crossing_wires = true;
            if (conn.state == WireState::OK) {
                pin.has_ok_crossing_wire = true;
                pin.wired_rate += std::max(0.0, conn.rate);
            }
            pin.underlying_port_ids.push_back(fromPort->id);
            pin.crossing_connection_ids.push_back(conn.id);
        } else {
            // External output entering activeSubgraph -> incoming (left) BoundaryPortal
            fromEp = VisualEndpointKey{VisualEndpointKind::BoundaryPortal, fromPort->id, "", true};
            auto pIt = portalMap.find(fromPort->id);
            if (pIt == portalMap.end()) {
                BoundaryPortalView pv;
                pv.peer_port_id = fromPort->id;
                pv.peer_node_id = fromNode->id;
                pv.peer_subgraph_id = fromNode->subgraph_id;
                pv.resource_key = fromRes;
                pv.is_incoming = true;
                pv.peer_label = formatPeerRelativeLabel(graph, activeSubgraphId, fromNode->subgraph_id, *fromNode);
                pv.peer_muted = graph.isNodeEffectivelyMuted(fromNode->id);
                pIt = portalMap.emplace(fromPort->id, std::move(pv)).first;
            }
            pIt->second.connection_ids.push_back(conn.id);
            if (conn.state == WireState::OK) {
                pIt->second.total_rate += std::max(0.0, conn.rate);
            }
            portalWireStates[fromPort->id].add(conn.state);

            if (toProj.kind == SubgraphProjKind::InActiveSelf) {
                portalConnectedBoxes[fromPort->id].push_back(ConnectedBoxRef{true, toNode->id});
            } else if (toProj.kind == SubgraphProjKind::UnderChildSubgraph) {
                portalConnectedBoxes[fromPort->id].push_back(ConnectedBoxRef{false, toProj.child_subgraph_id});
            }
        }

        VisualEndpointKey toEp;
        if (toProj.kind == SubgraphProjKind::InActiveSelf) {
            toEp = VisualEndpointKey{VisualEndpointKind::RealPort, toPort->id, "", false};
        } else if (toProj.kind == SubgraphProjKind::UnderChildSubgraph) {
            toEp = VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, toProj.child_subgraph_id, toRes, false};
            ProxyPinView& pin = getOrCreateProxyPin(toProj.child_subgraph_id, false, toRes);
            pin.has_crossing_wires = true;
            if (conn.state == WireState::OK) {
                pin.has_ok_crossing_wire = true;
                pin.wired_rate += std::max(0.0, conn.rate);
            }
            pin.underlying_port_ids.push_back(toPort->id);
            pin.crossing_connection_ids.push_back(conn.id);
        } else {
            // Leaving activeSubgraph to external input -> outgoing (right) BoundaryPortal
            toEp = VisualEndpointKey{VisualEndpointKind::BoundaryPortal, toPort->id, "", false};
            auto pIt = portalMap.find(toPort->id);
            if (pIt == portalMap.end()) {
                BoundaryPortalView pv;
                pv.peer_port_id = toPort->id;
                pv.peer_node_id = toNode->id;
                pv.peer_subgraph_id = toNode->subgraph_id;
                pv.resource_key = toRes;
                pv.is_incoming = false;
                pv.peer_label = formatPeerRelativeLabel(graph, activeSubgraphId, toNode->subgraph_id, *toNode);
                pv.peer_muted = graph.isNodeEffectivelyMuted(toNode->id);
                pIt = portalMap.emplace(toPort->id, std::move(pv)).first;
            }
            pIt->second.connection_ids.push_back(conn.id);
            if (conn.state == WireState::OK) {
                pIt->second.total_rate += std::max(0.0, conn.rate);
            }
            portalWireStates[toPort->id].add(conn.state);

            if (fromProj.kind == SubgraphProjKind::InActiveSelf) {
                portalConnectedBoxes[toPort->id].push_back(ConnectedBoxRef{true, fromNode->id});
            } else if (fromProj.kind == SubgraphProjKind::UnderChildSubgraph) {
                portalConnectedBoxes[toPort->id].push_back(ConnectedBoxRef{false, fromProj.child_subgraph_id});
            }
        }

        CrossingWaypointKey linkKey{activeSubgraphId, std::move(fromEp), std::move(toEp)};
        auto lIt = visualLinkMap.find(linkKey);
        if (lIt == visualLinkMap.end()) {
            VisualLinkView lv;
            lv.key = linkKey;
            lv.resource_key = !conn.resource_key.empty() ? conn.resource_key : fromRes;
            lIt = visualLinkMap.emplace(linkKey, std::move(lv)).first;
        }
        lIt->second.connection_ids.push_back(conn.id);
        if (conn.state == WireState::OK) {
            lIt->second.total_rate += std::max(0.0, conn.rate);
        }
        visualLinkWireStates[linkKey].add(conn.state);
    }

    std::sort(view.direct_connection_ids.begin(), view.direct_connection_ids.end());

    view.visual_links.reserve(visualLinkMap.size());
    for (auto& [key, lv] : visualLinkMap) {
        std::sort(lv.connection_ids.begin(), lv.connection_ids.end());
        lv.aggregate_state = visualLinkWireStates[key].resolve();
        view.visual_links.push_back(std::move(lv));
    }
    std::sort(view.visual_links.begin(), view.visual_links.end(),
              [](const VisualLinkView& a, const VisualLinkView& b) {
                  const uint64_t aFirst = a.connection_ids.empty() ? 0 : a.connection_ids.front();
                  const uint64_t bFirst = b.connection_ids.empty() ? 0 : b.connection_ids.front();
                  if (aFirst != bFirst) return aFirst < bFirst;
                  return a.resource_key < b.resource_key;
              });

    // 3. Unwired internal recipe ports + exposed internal virtual terminal stubs on each direct child subgraph O(|V| + |P|)
    for (size_t ci = 0; ci < view.subgraph_cards.size(); ++ci) {
        const uint64_t childSgId = view.subgraph_cards[ci].subgraph_id;
        const Subgraph* childSg = graph.getSubgraph(childSgId);
        if (!childSg) {
            continue;
        }
        const bool hideUnwired = childSg->hide_unwired_pins;
        for (const Node* node : nodesUnderCard[ci]) {
            if (!node || node->is_unresolved) {
                continue;
            }
            const bool effMuted = graph.isNodeEffectivelyMuted(node->id);

            if (node->isVirtualTerminal()) {
                if (node->local_only) {
                    continue;
                }
                const bool isSource = (node->kind == NodeKind::ResourceSource);
                const auto& pids = isSource ? node->output_ports : node->input_ports;
                if (pids.empty()) continue;
                const uint64_t pid = pids.front();
                const auto icIt = internalCardConnCountByPort.find(pid);
                if (icIt == internalCardConnCountByPort.end() || icIt->second == 0) {
                    continue; // Only expose internally-connected virtual terminals as replaceable stubs
                }
                const Port* port = graph.getPort(pid);
                if (!port || !port->active || port->resource_key.empty()) {
                    continue;
                }
                const bool pinIsOutput = !isSource; // Source = Input stub (left), Sink = Output stub (right)
                ProxyPinView& pin = getOrCreateProxyPin(childSgId, pinIsOutput, port->resource_key);
                pin.has_stub_terminals = true;
                if (!effMuted) {
                    pin.stub_rate += std::max(0.0, port->rate);
                }
                pin.stub_terminal_ids.push_back(node->id);
                pin.underlying_port_ids.push_back(pid);
                continue;
            }

            if (hideUnwired) {
                continue;
            }

            auto processPorts = [&](const std::vector<uint64_t>& portIds, bool isOutput) {
                for (uint64_t pid : portIds) {
                    const Port* port = graph.getPort(pid);
                    if (!port || !port->active || port->resource_key.empty()) {
                        continue;
                    }
                    if (wiredPorts.find(pid) != wiredPorts.end()) {
                        continue;
                    }
                    ProxyPinView& pin = getOrCreateProxyPin(childSgId, isOutput, port->resource_key);
                    pin.has_unwired_ports = true;
                    if (!effMuted) {
                        pin.unwired_rate += std::max(0.0, port->rate);
                    }
                    pin.unwired_port_ids.push_back(pid);
                    pin.underlying_port_ids.push_back(pid);
                }
            };
            processPorts(node->input_ports, false);
            processPorts(node->output_ports, true);
        }
    }

    // Finalize proxy pins: dedup/sort IDs, roll up excess & constraints/bottlenecks, distribute to cards
    for (auto& [bkey, pin] : proxyPinBuckets) {
        auto dedupSort = [](std::vector<uint64_t>& v) {
            std::sort(v.begin(), v.end());
            v.erase(std::unique(v.begin(), v.end()), v.end());
        };
        dedupSort(pin.underlying_port_ids);
        dedupSort(pin.unwired_port_ids);
        dedupSort(pin.stub_terminal_ids);
        dedupSort(pin.crossing_connection_ids);

        int bestModeRank = -1;
        for (uint64_t pid : pin.underlying_port_ids) {
            const Port* p = graph.getPort(pid);
            if (!p) continue;
            const bool nodeMuted = graph.isNodeEffectivelyMuted(p->node_id);

            if (pin.is_output && !nodeMuted) {
                pin.excess_rate += std::max(0.0, p->excess_rate);
            }
            if (!nodeMuted && !p->constraint_expr_error.empty()) {
                pin.has_formula_error = true;
            }
            const bool portHasConstraint = (p->user_constraint >= 0.0 || p->constraint_mode == ConstraintMode::PUSH);
            if (portHasConstraint) {
                pin.has_constraint = true;
                const ConstraintMode resolved = (solver != nullptr)
                    ? solver->getResolvedConstraintMode(pid)
                    : ConstraintMode::AUTO;
                const ConstraintMode effective = (resolved != ConstraintMode::AUTO) ? resolved : p->constraint_mode;
                const int rank = constraintModePriority(effective);
                if (rank > bestModeRank) {
                    bestModeRank = rank;
                    pin.single_user_mode = p->constraint_mode;
                    pin.single_resolved_mode = resolved;
                }
            }
            if (solver != nullptr && !nodeMuted) {
                if (solver->isGoalBottlenecked(pid)) {
                    pin.is_bottlenecked = true;
                    const double sat = solver->getGoalSaturation(pid);
                    if (sat >= 0.0 && (pin.min_goal_saturation < 0.0 || sat < pin.min_goal_saturation)) {
                        pin.min_goal_saturation = sat;
                    }
                }
                if (solver->isPortBindingCap(pid)) {
                    pin.is_active_cap = true;
                }
            }
        }
        if (pin.underlying_port_ids.size() == 1) {
            if (const Port* p = graph.getPort(pin.underlying_port_ids.front())) {
                pin.single_user_mode = p->constraint_mode;
                pin.single_resolved_mode = (solver != nullptr)
                    ? solver->getResolvedConstraintMode(p->id)
                    : ConstraintMode::AUTO;
            }
        }

        auto idxIt = childSgToCardIdx.find(pin.subgraph_id);
        if (idxIt != childSgToCardIdx.end()) {
            SubgraphCardView& card = view.subgraph_cards[idxIt->second];
            if (pin.is_output) {
                card.output_pins.push_back(std::move(pin));
            } else {
                card.input_pins.push_back(std::move(pin));
            }
        }
    }

    auto sortProxyPins = [&](std::vector<ProxyPinView>& pins) {
        std::sort(pins.begin(), pins.end(), [&](const ProxyPinView& a, const ProxyPinView& b) {
            const std::string nameA = resourceDisplayName(gameData, a.resource_key);
            const std::string nameB = resourceDisplayName(gameData, b.resource_key);
            if (nameA != nameB) {
                return naturalLess(nameA, nameB);
            }
            return a.resource_key < b.resource_key;
        });
    };

    // 4. Subgraph Card summary, metrics, health rollup & auto-icon resolution
    for (size_t ci = 0; ci < view.subgraph_cards.size(); ++ci) {
        SubgraphCardView& card = view.subgraph_cards[ci];
        sortProxyPins(card.input_pins);
        sortProxyPins(card.output_pins);

        const Subgraph* childSg = graph.getSubgraph(card.subgraph_id);
        size_t totalNodes = 0;
        size_t mutedNodes = 0;
        bool hasError = cardHasInvalidWire[ci];
        bool hasBottleneck = false;
        bool hasWarning = false;

        std::vector<gamedata::NodeMetricsResult> activeMetricResults;
        // machine_key -> {sumMachineCount, recipeNodeCount}
        std::unordered_map<std::string, std::pair<double, size_t>> machineStats;

        for (const Node* node : nodesUnderCard[ci]) {
            if (!node) continue;
            ++totalNodes;
            const bool effMuted = graph.isNodeEffectivelyMuted(node->id);
            if (effMuted) {
                ++mutedNodes;
            }

            if (node->isVirtualTerminal()) {
                ++card.total_virtual_terminals;
            } else {
                ++card.total_recipe_nodes;
                if (!node->is_unresolved && !node->machine_key.empty()) {
                    auto& ms = machineStats[node->machine_key];
                    ms.second += 1;
                    if (!effMuted) {
                        ms.first += std::max(0.0, node->machine_count);
                    }
                }
                if (!effMuted && !node->is_unresolved) {
                    card.total_machines += std::max(0.0, node->machine_count);
                }
            }

            if (!effMuted) {
                if (node->is_unresolved ||
                    !node->machine_constraint_error.empty() ||
                    !node->param_expr_errors.empty()) {
                    hasError = true;
                }
                for (uint64_t pid : node->input_ports) {
                    if (const Port* p = graph.getPort(pid); p && !p->constraint_expr_error.empty()) {
                        hasError = true;
                    }
                    if (solver != nullptr && solver->isGoalBottlenecked(pid)) {
                        hasBottleneck = true;
                    }
                }
                for (uint64_t pid : node->output_ports) {
                    if (const Port* p = graph.getPort(pid); p && !p->constraint_expr_error.empty()) {
                        hasError = true;
                    }
                    if (solver != nullptr && solver->isGoalBottlenecked(pid)) {
                        hasBottleneck = true;
                    }
                }

                if (const gamedata::NodeEval* eval = graph.getNodeEval(node->id)) {
                    if (eval->status == gamedata::EvalStatus::ERROR ||
                        eval->status == gamedata::EvalStatus::BLOCKED) {
                        hasError = true;
                    } else if (eval->status == gamedata::EvalStatus::WARNING) {
                        hasWarning = true;
                    }
                }

                if (solver != nullptr) {
                    if (solver->isNodeGoalBottlenecked(node->id)) {
                        hasBottleneck = true;
                    }
                    if (!node->is_unresolved) {
                        if (const gamedata::NodeMetricsResult* mr = solver->getNodeMetrics(node->id)) {
                            activeMetricResults.push_back(*mr);
                            for (const auto& mdef : gameData.metrics) {
                                if (const auto* nm = mr->findMetric(mdef.id);
                                    nm && nm->enabled && nm->status == gamedata::EvalStatus::ERROR) {
                                    hasError = true;
                                }
                            }
                        }
                    }
                }
            }
        }

        card.all_descendants_muted = (totalNodes > 0 && mutedNodes == totalNodes);

        if (hasError) {
            card.health = SubgraphHealth::Error;
        } else if (hasBottleneck) {
            card.health = SubgraphHealth::Bottleneck;
        } else if (hasWarning) {
            card.health = SubgraphHealth::Warning;
        } else if (card.is_effectively_muted || card.all_descendants_muted) {
            card.health = SubgraphHealth::Muted;
        } else {
            card.health = SubgraphHealth::Ok;
        }

        if (!activeMetricResults.empty()) {
            const std::vector<gamedata::MetricTotal> allTotals =
                gamedata::aggregateMetricTotals(gameData, activeMetricResults);
            for (const auto& mt : allTotals) {
                const gamedata::MetricDef* mdef = gameData.findMetric(mt.metric_id);
                if (mdef && metricHasTotalsDisplay(*mdef) && mt.has_value && mt.contributing_nodes > 0) {
                    card.summary_metrics.push_back(mt);
                }
            }
        }

        // Auto-icon resolution (§3.3 Step 4)
        if (childSg && childSg->icon.kind != SubgraphIconKind::Auto && !childSg->icon.id.empty()) {
            card.resolved_icon_kind = childSg->icon.kind;
            card.resolved_icon_id = childSg->icon.id;
        } else if (!card.output_pins.empty()) {
            // 1. Primary output resource: highest wired_rate + unwired_rate + stub_rate (tie-break: sorted order)
            const ProxyPinView* bestPin = &card.output_pins.front();
            double bestRate = bestPin->wired_rate + bestPin->unwired_rate + bestPin->stub_rate;
            for (size_t i = 1; i < card.output_pins.size(); ++i) {
                const double r = card.output_pins[i].wired_rate + card.output_pins[i].unwired_rate +
                                 card.output_pins[i].stub_rate;
                if (r > bestRate + kRateTieEpsilon) {
                    bestRate = r;
                    bestPin = &card.output_pins[i];
                }
            }
            card.resolved_icon_kind = SubgraphIconKind::Resource;
            card.resolved_icon_id = bestPin->resource_key;
        } else if (!machineStats.empty()) {
            // 2. Dominant machine: highest machine_count, tie-break most recipe nodes, then alphabetical
            std::string bestMach;
            double bestCount = -1.0;
            size_t bestNodes = 0;
            for (const auto& [mkey, stats] : machineStats) {
                const bool better =
                    bestMach.empty() ||
                    (stats.first > bestCount + kRateTieEpsilon) ||
                    (std::abs(stats.first - bestCount) <= kRateTieEpsilon && stats.second > bestNodes) ||
                    (std::abs(stats.first - bestCount) <= kRateTieEpsilon && stats.second == bestNodes && mkey < bestMach);
                if (better) {
                    bestMach = mkey;
                    bestCount = stats.first;
                    bestNodes = stats.second;
                }
            }
            card.resolved_icon_kind = SubgraphIconKind::Machine;
            card.resolved_icon_id = std::move(bestMach);
        } else {
            // 3. Built-in vector subgraph glyph
            card.resolved_icon_kind = SubgraphIconKind::Auto;
            card.resolved_icon_id.clear();
        }
    }

    // 5. Boundary Portal auto-placement & de-overlap (only inside non-Root subgraphs)
    if (activeSg != nullptr && !portalMap.empty()) {
        view.portals.reserve(portalMap.size());
        for (auto& [peerPortId, pv] : portalMap) {
            std::sort(pv.connection_ids.begin(), pv.connection_ids.end());
            pv.aggregate_state = portalWireStates[peerPortId].resolve();

            auto savedIt = activeSg->portal_positions.find(peerPortId);
            if (savedIt != activeSg->portal_positions.end() && savedIt->second.isFinite()) {
                pv.position = savedIt->second;
                pv.has_saved_position = true;
            } else {
                pv.has_saved_position = false;
                float minLeftX = std::numeric_limits<float>::infinity();
                float maxRightX = -std::numeric_limits<float>::infinity();
                double sumCenterY = 0.0;
                size_t boxCount = 0;

                auto boxIt = portalConnectedBoxes.find(peerPortId);
                if (boxIt != portalConnectedBoxes.end()) {
                    std::unordered_set<uint64_t> seenNodes;
                    std::unordered_set<uint64_t> seenSubgraphs;
                    for (const ConnectedBoxRef& ref : boxIt->second) {
                        Vec2 pos{0.0f, 0.0f};
                        Vec2 sz{0.0f, 0.0f};
                        if (ref.is_node) {
                            if (!seenNodes.insert(ref.id).second) continue;
                            const Node* n = graph.getNode(ref.id);
                            if (!n) continue;
                            pos = n->position.isFinite() ? n->position : Vec2{0.0f, 0.0f};
                            sz = (n->size.isFinite() && n->size.x > 0.0f && n->size.y > 0.0f)
                                ? n->size : kFallbackNodeSize;
                        } else {
                            if (!seenSubgraphs.insert(ref.id).second) continue;
                            const Subgraph* sg = graph.getSubgraph(ref.id);
                            if (!sg) continue;
                            pos = sg->position.isFinite() ? sg->position : Vec2{0.0f, 0.0f};
                            sz = (sg->size.isFinite() && sg->size.x > 0.0f && sg->size.y > 0.0f)
                                ? sg->size : kFallbackSubgraphCardSize;
                        }
                        minLeftX = std::min(minLeftX, pos.x);
                        maxRightX = std::max(maxRightX, pos.x + sz.x);
                        sumCenterY += static_cast<double>(pos.y) + static_cast<double>(sz.y) * 0.5;
                        ++boxCount;
                    }
                }

                if (boxCount > 0) {
                    const float avgCenterY = static_cast<float>(sumCenterY / static_cast<double>(boxCount));
                    const float y = avgCenterY - kPortalCardHeight * 0.5f;
                    const float x = pv.is_incoming
                        ? (minLeftX - kPortalAutoMarginX)
                        : (maxRightX + kPortalAutoMarginX - portalWidthHint);
                    pv.position = Vec2{x, y};
                } else {
                    pv.position = pv.is_incoming
                        ? Vec2{-kPortalAutoMarginX, 0.0f}
                        : Vec2{kPortalAutoMarginX - portalWidthHint, 0.0f};
                }
            }
            view.portals.push_back(std::move(pv));
        }

        // De-overlap auto-placed incoming and outgoing portals independently
        auto deoverlapSide = [&](bool incomingSide) {
            std::vector<size_t> indices;
            for (size_t i = 0; i < view.portals.size(); ++i) {
                if (!view.portals[i].has_saved_position && view.portals[i].is_incoming == incomingSide) {
                    indices.push_back(i);
                }
            }
            std::sort(indices.begin(), indices.end(), [&](size_t a, size_t b) {
                const auto& pa = view.portals[a];
                const auto& pb = view.portals[b];
                if (pa.position.y != pb.position.y) {
                    return pa.position.y < pb.position.y;
                }
                return pa.peer_port_id < pb.peer_port_id;
            });
            for (size_t i = 1; i < indices.size(); ++i) {
                auto& prev = view.portals[indices[i - 1]];
                auto& cur = view.portals[indices[i]];
                if (cur.position.y < prev.position.y + kPortalDeoverlapStrideY) {
                    cur.position.y = prev.position.y + kPortalDeoverlapStrideY;
                }
            }
        };
        deoverlapSide(true);
        deoverlapSide(false);

        std::sort(view.portals.begin(), view.portals.end(),
                  [](const BoundaryPortalView& a, const BoundaryPortalView& b) {
                      return a.peer_port_id < b.peer_port_id;
                  });
    }

    return view;
}

// ============================================================================
// SubgraphHandleTable
// ============================================================================

uint64_t SubgraphHandleTable::internProxyPin(const ProxyPinHandleKey& key) {
    auto it = m_proxyKeyToId.find(key);
    if (it != m_proxyKeyToId.end()) {
        return it->second;
    }
    const uint64_t id = m_nextProxyPinId++;
    m_proxyKeyToId.emplace(key, id);
    m_proxyIdToKey.emplace(id, key);
    return id;
}

const ProxyPinHandleKey* SubgraphHandleTable::findProxyPin(uint64_t internedId) const {
    auto it = m_proxyIdToKey.find(internedId);
    return (it != m_proxyIdToKey.end()) ? &it->second : nullptr;
}

uint64_t SubgraphHandleTable::internVisualLink(const CrossingWaypointKey& key) {
    auto it = m_visualLinkKeyToId.find(key);
    if (it != m_visualLinkKeyToId.end()) {
        return it->second;
    }
    const uint64_t id = m_nextVisualLinkId++;
    m_visualLinkKeyToId.emplace(key, id);
    m_visualLinkIdToKey.emplace(id, key);
    return id;
}

const CrossingWaypointKey* SubgraphHandleTable::findVisualLink(uint64_t internedId) const {
    auto it = m_visualLinkIdToKey.find(internedId);
    return (it != m_visualLinkIdToKey.end()) ? &it->second : nullptr;
}

void SubgraphHandleTable::clear() {
    m_nextProxyPinId = 1;
    m_nextVisualLinkId = 1;
    m_proxyKeyToId.clear();
    m_proxyIdToKey.clear();
    m_visualLinkKeyToId.clear();
    m_visualLinkIdToKey.clear();
}

// ============================================================================
// Cross-Boundary Wiring & Smart Naming Helpers
// ============================================================================

std::vector<CompatibleInnerPort> collectCompatibleInnerPorts(
    const FactoryGraph& graph,
    uint64_t subgraphId,
    std::string_view resourceKey,
    bool wantInput,
    uint64_t excludePortId) {
    std::vector<CompatibleInnerPort> results;
    if (resourceKey.empty()) {
        return results;
    }
    if (subgraphId != kRootSubgraphId && graph.getSubgraph(subgraphId) == nullptr) {
        return results;
    }

    uint64_t excludeNodeId = static_cast<uint64_t>(-1);
    if (excludePortId != static_cast<uint64_t>(-1)) {
        if (const Port* ep = graph.getPort(excludePortId)) {
            excludeNodeId = ep->node_id;
        }
    }

    // Build set of wired ports and internal-to-subgraph peer counts in one O(|E|) pass
    const std::vector<uint64_t> descendantNodeIds = graph.collectSubgraphDescendantNodes(subgraphId);
    std::unordered_set<uint64_t> descendantNodeSet(descendantNodeIds.begin(), descendantNodeIds.end());

    std::unordered_set<uint64_t> wiredPortIds;
    std::unordered_map<uint64_t, size_t> internalPeerCountByPort;
    for (const Connection& c : graph.getConnections()) {
        if (c.state != WireState::INVALID) {
            wiredPortIds.insert(c.from_port);
            wiredPortIds.insert(c.to_port);
            const Port* fp = graph.getPort(c.from_port);
            const Port* tp = graph.getPort(c.to_port);
            if (fp && tp &&
                descendantNodeSet.count(fp->node_id) > 0 &&
                descendantNodeSet.count(tp->node_id) > 0) {
                ++internalPeerCountByPort[c.from_port];
                ++internalPeerCountByPort[c.to_port];
            }
        }
    }

    for (uint64_t nid : descendantNodeIds) {
        if (nid == excludeNodeId) continue;
        const Node* node = graph.getNode(nid);
        if (!node || node->is_unresolved || graph.isNodeEffectivelyMuted(nid)) {
            continue;
        }
        if (node->isVirtualTerminal()) {
            // Exposed internal ResourceSource matches wantInput=true (input stub);
            // exposed internal ResourceSink matches wantInput=false (output stub).
            if (node->local_only) continue;
            const bool isSource = (node->kind == NodeKind::ResourceSource);
            if (isSource != wantInput) continue;
            const auto& pids = isSource ? node->output_ports : node->input_ports;
            if (pids.empty()) continue;
            const uint64_t pid = pids.front();
            if (pid == excludePortId) continue;
            const auto peerIt = internalPeerCountByPort.find(pid);
            if (peerIt == internalPeerCountByPort.end() || peerIt->second == 0) {
                continue;
            }
            const Port* port = graph.getPort(pid);
            if (!port || !port->active || port->resource_key != resourceKey) {
                continue;
            }
            CompatibleInnerPort item;
            item.port_id = pid;
            item.node_id = nid;
            item.node_name = !node->name.empty() ? node->name : ("Node #" + std::to_string(nid));
            item.relative_path = formatRelativeSubgraphPath(graph, subgraphId, node->subgraph_id);
            item.is_unwired = false;
            item.is_virtual_stub = true;
            item.stub_peer_count = peerIt->second;
            item.current_rate = port->rate;
            results.push_back(std::move(item));
            continue;
        }
        const auto& portList = wantInput ? node->input_ports : node->output_ports;
        for (uint64_t pid : portList) {
            if (pid == excludePortId) continue;
            const Port* port = graph.getPort(pid);
            if (!port || !port->active || port->resource_key != resourceKey) {
                continue;
            }
            CompatibleInnerPort item;
            item.port_id = pid;
            item.node_id = nid;
            item.node_name = !node->name.empty() ? node->name : ("Node #" + std::to_string(nid));
            item.relative_path = formatRelativeSubgraphPath(graph, subgraphId, node->subgraph_id);
            item.is_unwired = (wiredPortIds.find(pid) == wiredPortIds.end());
            item.current_rate = port->rate;
            if (excludePortId != static_cast<uint64_t>(-1)) {
                const uint64_t fromP = wantInput ? excludePortId : pid;
                const uint64_t toP = wantInput ? pid : excludePortId;
                item.already_connected_to_exclude = graph.connectionExists(fromP, toP);
            }
            results.push_back(std::move(item));
        }
    }

    std::sort(results.begin(), results.end(), [](const CompatibleInnerPort& a, const CompatibleInnerPort& b) {
        if (a.is_virtual_stub != b.is_virtual_stub) {
            return a.is_virtual_stub && !b.is_virtual_stub; // Replaceable virtual stubs first
        }
        if (a.is_unwired != b.is_unwired) {
            return a.is_unwired && !b.is_unwired; // Then unwired real ports
        }
        const std::string keyA = a.relative_path.empty() ? a.node_name : (a.relative_path + " / " + a.node_name);
        const std::string keyB = b.relative_path.empty() ? b.node_name : (b.relative_path + " / " + b.node_name);
        if (keyA != keyB) {
            return naturalLess(keyA, keyB);
        }
        return a.port_id < b.port_id;
    });

    return results;
}

bool subgraphHasCompatibleInnerPort(
    const FactoryGraph& graph,
    uint64_t subgraphId,
    std::string_view resourceKey,
    bool wantInput,
    uint64_t excludeNodeId) {
    if (resourceKey.empty()) {
        return false;
    }
    if (subgraphId != kRootSubgraphId && graph.getSubgraph(subgraphId) == nullptr) {
        return false;
    }
    if (subgraphId != kRootSubgraphId && graph.isSubgraphEffectivelyMuted(subgraphId)) {
        return false;
    }

    const std::vector<uint64_t> descendantNodeIds = graph.collectSubgraphDescendantNodes(subgraphId);
    for (uint64_t nid : descendantNodeIds) {
        if (nid == excludeNodeId) continue;
        const Node* node = graph.getNode(nid);
        if (!node || node->is_unresolved || graph.isNodeEffectivelyMuted(nid)) {
            continue;
        }
        if (node->isVirtualTerminal()) {
            if (node->local_only) continue;
            const bool isSource = (node->kind == NodeKind::ResourceSource);
            if (isSource != wantInput) continue;
            const auto& pids = isSource ? node->output_ports : node->input_ports;
            if (pids.empty()) continue;
            const Port* port = graph.getPort(pids.front());
            if (!port || !port->active || port->resource_key != resourceKey) continue;
            const uint64_t stubPid = port->id;
            for (const Connection& c : graph.getConnections()) {
                if (c.state == WireState::INVALID) continue;
                if (isSource && c.from_port == stubPid) {
                    const Port* peerP = graph.getPort(c.to_port);
                    if (peerP && graph.isNodeInSubgraphSubtree(peerP->node_id, subgraphId)) {
                        return true;
                    }
                } else if (!isSource && c.to_port == stubPid) {
                    const Port* peerP = graph.getPort(c.from_port);
                    if (peerP && graph.isNodeInSubgraphSubtree(peerP->node_id, subgraphId)) {
                        return true;
                    }
                }
            }
            continue;
        }
        const auto& portList = wantInput ? node->input_ports : node->output_ports;
        for (uint64_t pid : portList) {
            const Port* port = graph.getPort(pid);
            if (port && port->active && port->resource_key == resourceKey) {
                return true;
            }
        }
    }
    return false;
}

std::string proposeSubgraphName(
    const FactoryGraph& graph,
    uint64_t parentSubgraphId,
    std::span<const uint64_t> nodeIds,
    std::span<const uint64_t> childSubgraphIds) {
    std::unordered_set<uint64_t> groupedNodeIds;
    for (uint64_t nid : nodeIds) {
        if (graph.getNode(nid) != nullptr) {
            groupedNodeIds.insert(nid);
        }
    }
    for (uint64_t sgId : childSubgraphIds) {
        if (graph.getSubgraph(sgId) != nullptr) {
            for (uint64_t nid : graph.collectSubgraphDescendantNodes(sgId)) {
                groupedNodeIds.insert(nid);
            }
        }
    }

    std::unordered_map<std::string, double> outputRates;
    std::unordered_set<uint64_t> wiredPortIds;

    for (const Connection& conn : graph.getConnections()) {
        if (conn.state == WireState::INVALID) continue;
        const Port* fromPort = graph.getPort(conn.from_port);
        const Port* toPort = graph.getPort(conn.to_port);
        if (!fromPort || !toPort) continue;
        wiredPortIds.insert(fromPort->id);
        wiredPortIds.insert(toPort->id);

        const bool fromIn = groupedNodeIds.count(fromPort->node_id) > 0;
        const bool toIn = groupedNodeIds.count(toPort->node_id) > 0;
        if (fromIn && !toIn && !fromPort->resource_key.empty()) {
            const double rate = (conn.state == WireState::OK) ? std::max(0.0, conn.rate) : 0.0;
            outputRates[fromPort->resource_key] += rate;
        }
    }

    for (uint64_t nid : groupedNodeIds) {
        const Node* node = graph.getNode(nid);
        if (!node || node->is_unresolved) continue;
        const bool effMuted = graph.isNodeEffectivelyMuted(nid);
        if (node->isVirtualTerminal()) {
            // Exposed ResourceSink inside the grouped set represents an output product of the subgraph
            if (node->kind == NodeKind::ResourceSink && !node->local_only && !node->input_ports.empty()) {
                const Port* port = graph.getPort(node->input_ports.front());
                if (port && port->active && !port->resource_key.empty() && wiredPortIds.count(port->id) > 0) {
                    const double rate = effMuted ? 0.0 : std::max(0.0, port->rate);
                    outputRates[port->resource_key] += rate;
                }
            }
            continue;
        }
        for (uint64_t pid : node->output_ports) {
            const Port* port = graph.getPort(pid);
            if (!port || !port->active || port->resource_key.empty()) continue;
            if (wiredPortIds.count(pid) > 0) continue;
            const double rate = effMuted ? 0.0 : std::max(0.0, port->rate);
            outputRates[port->resource_key] += rate;
        }
    }

    const GameData& gameData = graph.getGameData();
    if (outputRates.size() == 1) {
        return resourceDisplayName(gameData, outputRates.begin()->first);
    }
    if (outputRates.size() > 1) {
        std::string bestRes;
        double bestRate = -1.0;
        double secondBestRate = -1.0;
        for (const auto& [resKey, rate] : outputRates) {
            if (rate > bestRate) {
                secondBestRate = bestRate;
                bestRate = rate;
                bestRes = resKey;
            } else if (rate > secondBestRate) {
                secondBestRate = rate;
            }
        }
        if (bestRate > kRateTieEpsilon && bestRate > secondBestRate + kRateTieEpsilon) {
            return resourceDisplayName(gameData, bestRes);
        }
    }

    // Fallback: "Subgraph N" (smallest positive integer unused among siblings in parentSubgraphId)
    std::unordered_set<std::string> siblingNames;
    for (uint64_t siblingId : graph.getDirectChildSubgraphs(parentSubgraphId)) {
        if (const Subgraph* sg = graph.getSubgraph(siblingId)) {
            siblingNames.insert(sg->name);
        }
    }
    for (size_t n = 1; ; ++n) {
        std::string candidate = "Subgraph " + std::to_string(n);
        if (siblingNames.find(candidate) == siblingNames.end()) {
            return candidate;
        }
    }
}

// ============================================================================
// SubgraphNavHistory & Ancestor Fallback (§6.5, §7.1)
// ============================================================================

void SubgraphNavHistory::push(uint64_t subgraphId) {
    if (entries.empty()) {
        entries.push_back(subgraphId);
        cursor = 0;
        return;
    }
    if (cursor >= entries.size()) {
        cursor = entries.size() - 1;
    }
    if (entries[cursor] == subgraphId) {
        return;
    }
    if (cursor + 1 < entries.size()) {
        entries.resize(cursor + 1);
    }
    entries.push_back(subgraphId);
    cursor = entries.size() - 1;

    if (entries.size() > kMaxEntries) {
        const size_t excess = entries.size() - kMaxEntries;
        entries.erase(entries.begin(), entries.begin() + static_cast<std::ptrdiff_t>(excess));
        cursor = (cursor >= excess) ? (cursor - excess) : 0;
    }
}

bool SubgraphNavHistory::canGoBack(const FactoryGraph& g) const {
    if (entries.empty() || cursor == 0 || cursor >= entries.size()) {
        return false;
    }
    const uint64_t current = entries[cursor];
    for (size_t i = cursor; i-- > 0;) {
        if (subgraphExistsOrRoot(g, entries[i]) && entries[i] != current) {
            return true;
        }
    }
    return false;
}

bool SubgraphNavHistory::canGoForward(const FactoryGraph& g) const {
    if (entries.empty() || cursor + 1 >= entries.size()) {
        return false;
    }
    const uint64_t current = entries[cursor];
    for (size_t i = cursor + 1; i < entries.size(); ++i) {
        if (subgraphExistsOrRoot(g, entries[i]) && entries[i] != current) {
            return true;
        }
    }
    return false;
}

std::optional<uint64_t> SubgraphNavHistory::goBack(const FactoryGraph& g) {
    if (entries.empty() || cursor == 0 || cursor >= entries.size()) {
        return std::nullopt;
    }
    const uint64_t current = entries[cursor];
    for (size_t i = cursor; i-- > 0;) {
        if (subgraphExistsOrRoot(g, entries[i]) && entries[i] != current) {
            cursor = i;
            return entries[cursor];
        }
    }
    return std::nullopt;
}

std::optional<uint64_t> SubgraphNavHistory::goForward(const FactoryGraph& g) {
    if (entries.empty() || cursor + 1 >= entries.size()) {
        return std::nullopt;
    }
    const uint64_t current = entries[cursor];
    for (size_t i = cursor + 1; i < entries.size(); ++i) {
        if (subgraphExistsOrRoot(g, entries[i]) && entries[i] != current) {
            cursor = i;
            return entries[cursor];
        }
    }
    return std::nullopt;
}

void SubgraphNavHistory::reset(uint64_t initialId) {
    entries.clear();
    entries.push_back(initialId);
    cursor = 0;
}

uint64_t resolveSurvivingSubgraphAncestor(
    const FactoryGraph& graph,
    std::span<const uint64_t> ancestorChain) {
    for (size_t i = ancestorChain.size(); i-- > 0;) {
        const uint64_t candidate = ancestorChain[i];
        if (candidate == kRootSubgraphId || graph.getSubgraph(candidate) != nullptr) {
            return candidate;
        }
    }
    return kRootSubgraphId;
}

BreadcrumbLayout computeBreadcrumbLayout(
    std::span<const float> segmentWidths,
    float separatorWidth,
    float ellipsisWidth,
    float maxTotalWidth) {
    BreadcrumbLayout out;
    const size_t n = segmentWidths.size();
    if (n == 0) {
        return out;
    }

    const float sep = std::max(0.0f, separatorWidth);
    const float ellip = std::max(0.0f, ellipsisWidth);

    float fullWidth = 0.0f;
    for (size_t i = 0; i < n; ++i) {
        fullWidth += std::max(0.0f, segmentWidths[i]);
        if (i + 1 < n) {
            fullWidth += sep;
        }
    }

    if (n <= 2 || fullWidth <= maxTotalWidth) {
        out.leading_indices.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            out.leading_indices.push_back(i);
        }
        return out;
    }

    // Collapse middle ancestors: always show [0] > [...] > [kept trailing...] > [n-1].
    out.leading_indices.push_back(0);
    float usedWidth = std::max(0.0f, segmentWidths[0]) + sep + ellip + sep + std::max(0.0f, segmentWidths[n - 1]);

    std::vector<size_t> keptMiddleReverse;
    for (size_t i = n - 1; i-- > 2;) {
        const float w = std::max(0.0f, segmentWidths[i]);
        if (usedWidth + sep + w <= maxTotalWidth) {
            usedWidth += sep + w;
            keptMiddleReverse.push_back(i);
        } else {
            break;
        }
    }

    for (size_t k = keptMiddleReverse.size(); k-- > 0;) {
        out.trailing_indices.push_back(keptMiddleReverse[k]);
    }
    out.trailing_indices.push_back(n - 1);

    const size_t firstTrailing = out.trailing_indices.front();
    for (size_t i = 1; i < firstTrailing; ++i) {
        out.collapsed_indices.push_back(i);
    }
    return out;
}
