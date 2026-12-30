#include "core/graph/ProductionGeneratorInternal.h"

#include <absl/log/log.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/GraphLayout.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/SubgraphView.h"

namespace generator_detail {

namespace {

constexpr size_t kMaxWysiwygIterations = 32;

struct ActiveNodeInfo {
    size_t cand_idx = 0;
    uint64_t node_id = static_cast<uint64_t>(-1);
    double lp_crafts = 0.0;
    double lp_machines = 0.0;
    bool pinned_limit = false;
    bool pinned_target = false;
};

struct ActiveSourceInfo {
    size_t cone_slot = 0;
    uint32_t res_idx = 0;
    uint64_t node_id = static_cast<uint64_t>(-1);
    uint64_t port_id = static_cast<uint64_t>(-1);
    double lp_rate = 0.0;
    bool pinned_limit = false;
    bool pinned_target = false;
};

struct ActiveSinkInfo {
    uint32_t res_idx = 0;
    uint64_t node_id = static_cast<uint64_t>(-1);
    uint64_t port_id = static_cast<uint64_t>(-1);
    double target_rate = 0.0;
};

struct PortFlowBucket {
    uint64_t port_id = 0;
    uint64_t node_id = 0;
    bool is_virtual = false;
    double remaining = 0.0;
};

struct PreviewSolvedSnapshot {
    std::vector<std::tuple<uint64_t, double, double>> nodes; // id, crafts, machine_count
    std::vector<std::tuple<uint64_t, double, double>> ports; // id, rate, excess_rate
    std::vector<std::pair<uint64_t, double>> conns;          // id, rate
};

} // namespace

bool GenerateContext::runStageFSynthesizeAndLayout() {
    // ------------------------------------------------------------------------
    // 4. Stage F — Graph Synthesis, Spanning-Forest Wiring, WYSIWYG & Layout
    // ------------------------------------------------------------------------
    const absl::Time tSynthStart = absl::Now();
    const size_t numCands = candidates.size();
    const size_t numConeRes = coneResources.size();

    auto previewGraph = std::make_unique<FactoryGraph>(pkg);
    previewGraph->setRateUnit(displayUnit);
    previewGraph->setDisplayPrecision(req.display_precision);

    // Mirror active project globals
    if (storedGlobals != nullptr) {
        for (const auto& [gid, val] : *storedGlobals) {
            previewGraph->setGlobalParam(gid, val);
        }
    } else {
        for (const auto& gdef : pkg->globals) {
            auto it = globals.resolved_values.find(gdef.id);
            if (it != globals.resolved_values.end()) {
                previewGraph->setGlobalParam(gdef.id, it->second);
            }
        }
    }
    for (const std::string& pm : preferredMachines) {
        previewGraph->setMachinePreferred(pm, true);
    }

    // 4.1 Create active recipe nodes in deterministic order
    std::vector<ActiveNodeInfo> activeNodes;

    for (size_t k = 0; k < numCands; ++k) {
        if (xSol[k] <= 0.0) continue;
        materializeCandidateParams(*pkg, candidates[k]);
        const auto& cand = candidates[k];
        const gamedata::Recipe& rec = pkg->recipes[cand.recipe_idx];

        const uint64_t nid = previewGraph->addNodeWithParams(rec.name, rec.id, cand.machine_id, cand.params);

        // If this is an extractor for a finite-capped raw resource, pin the cap if single-extractor
        if (cand.is_extractor) {
            for (const auto& [resIdx, amt] : cand.out_amounts) {
                if (!inputUnlimited[resIdx] && availInput[resIdx]) {
                    const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                    const double expectedRate = amt * xSol[k];
                    const double capToSet = (extractorsByCone[c].size() == 1)
                        ? inputCap[resIdx]
                        : expectedRate;
                    for (const auto& pe : cand.ports) {
                        if (!pe.is_input && pe.res_idx == resIdx) {
                            if (Port* p = previewGraph->getPortBySlot(nid, pe.slot_key)) {
                                previewGraph->setPortConstraint(p->id, capToSet, ConstraintMode::LIMIT);
                            }
                            break;
                        }
                    }
                }
            }
        }

        activeNodes.push_back(ActiveNodeInfo{
            k, nid, xSol[k], xSol[k] * cand.craft_time_s, false, false
        });
    }

    // 4.2 Create external ResourceSource terminals
    std::vector<ActiveSourceInfo> activeSources;

    for (size_t c = 0; c < numConeRes; ++c) {
        if (uSol[c] <= 1e-12) continue;
        const uint32_t resIdx = coneResources[c];
        const std::string& rid = pkg->resources[resIdx].id;
        const uint64_t srcId = previewGraph->addVirtualNode(NodeKind::ResourceSource, rid);
        const Node* srcNode = previewGraph->getNode(srcId);
        uint64_t outPid = (srcNode && !srcNode->output_ports.empty())
            ? srcNode->output_ports.front()
            : static_cast<uint64_t>(-1);

        if (outPid != static_cast<uint64_t>(-1) && !inputUnlimited[resIdx]) {
            bool setViaExpr = false;
            if (const GeneratorInputSpec* uspec = userInputSpec[resIdx];
                uspec != nullptr && !uspec->limit_expr.empty()) {
                if (auto parsed = evaluateRateExprToCanonical(*pkg, rid, uspec->limit_expr, uspec->limit_unit);
                    parsed.has_value() && std::abs(*parsed - inputCap[resIdx]) <= 1e-6 * std::max(1.0, inputCap[resIdx])) {
                    previewGraph->setPortConstraintExpr(outPid, uspec->limit_expr, uspec->limit_unit, ConstraintMode::LIMIT);
                    setViaExpr = true;
                }
            }
            if (!setViaExpr) {
                previewGraph->setPortConstraint(outPid, inputCap[resIdx], ConstraintMode::LIMIT);
            }
        }

        activeSources.push_back(ActiveSourceInfo{c, resIdx, srcId, outPid, uSol[c], false, false});
    }

    // 4.3 Create desired ResourceSink terminals
    std::vector<ActiveSinkInfo> activeSinks;

    for (const auto& t : targets) {
        const bool isCoProd = (t.mode == GeneratorTargetMode::CoProduct);
        double sinkRate = t.rate_per_s;
        if (isCoProd) {
            const int32_t slot = resToConeSlot[t.res_idx];
            sinkRate = (slot >= 0) ? sSol[static_cast<size_t>(slot)] : 0.0;
            if (sinkRate <= kZeroEps) {
                continue;
            }
        }
        const uint64_t sinkId = previewGraph->addVirtualNode(NodeKind::ResourceSink, t.res_id);
        const Node* sinkNode = previewGraph->getNode(sinkId);
        uint64_t inPid = (sinkNode && !sinkNode->input_ports.empty())
            ? sinkNode->input_ports.front()
            : static_cast<uint64_t>(-1);

        if (inPid != static_cast<uint64_t>(-1)) {
            bool setViaExpr = false;
            if (!isCoProd && t.spec_count == 1 && !t.single_rate_expr.empty()) {
                if (auto parsed = evaluateRateExprToCanonical(*pkg, t.res_id, t.single_rate_expr, t.single_rate_unit);
                    parsed.has_value() && std::abs(*parsed - sinkRate) <= 1e-6 * std::max(1.0, sinkRate)) {
                    previewGraph->setPortConstraintExpr(inPid, t.single_rate_expr, t.single_rate_unit, ConstraintMode::TARGET);
                    setViaExpr = true;
                }
            }
            if (!setViaExpr) {
                previewGraph->setPortConstraint(inPid, sinkRate, ConstraintMode::TARGET);
            }
        }

        activeSinks.push_back(ActiveSinkInfo{t.res_idx, sinkId, inPid, sinkRate});
    }

    if (previewGraph->hasDirtyNodes()) {
        previewGraph->evaluateDirtyNodes();
    }

    // 4.4 Minimum-Edge Greedy Spanning-Forest Flow Wiring (Per Resource)
    std::unordered_map<uint32_t, std::vector<PortFlowBucket>> supplyByRes;
    std::unordered_map<uint32_t, std::vector<PortFlowBucket>> demandByRes;

    constexpr double kWireFlowEps = 1e-12;
    for (const auto& an : activeNodes) {
        const auto& cand = candidates[an.cand_idx];
        for (const auto& pe : cand.ports) {
            const Port* p = previewGraph->getPortBySlot(an.node_id, pe.slot_key);
            if (!p || !p->active) continue;
            const double rate = pe.amount_per_craft * an.lp_crafts;
            if (rate <= kWireFlowEps) continue;
            PortFlowBucket b{p->id, an.node_id, false, rate};
            if (pe.is_input) {
                demandByRes[pe.res_idx].push_back(b);
            } else {
                supplyByRes[pe.res_idx].push_back(b);
            }
        }
    }
    for (const auto& as : activeSources) {
        if (as.port_id != static_cast<uint64_t>(-1) && as.lp_rate > kWireFlowEps) {
            supplyByRes[as.res_idx].push_back(PortFlowBucket{as.port_id, as.node_id, true, as.lp_rate});
        }
    }
    for (const auto& sk : activeSinks) {
        if (sk.port_id != static_cast<uint64_t>(-1) && sk.target_rate > kWireFlowEps) {
            demandByRes[sk.res_idx].push_back(PortFlowBucket{sk.port_id, sk.node_id, true, sk.target_rate});
        }
    }

    // Wire per resource in deterministic res_idx order
    for (uint32_t resIdx : coneResources) {
        auto supIt = supplyByRes.find(resIdx);
        auto demIt = demandByRes.find(resIdx);
        if (supIt == supplyByRes.end() || demIt == demandByRes.end()) continue;

        auto& supplies = supIt->second;
        auto& demands = demIt->second;

        // Step 2a: Autocatalytic self-loops on the same node
        for (auto& s : supplies) {
            if (s.remaining <= kWireFlowEps || s.is_virtual) continue;
            for (auto& d : demands) {
                if (d.remaining <= kWireFlowEps || d.node_id != s.node_id) continue;
                const double flow = std::min(s.remaining, d.remaining);
                if (flow > kWireFlowEps) {
                    if (!previewGraph->connectionExists(s.port_id, d.port_id)) {
                        previewGraph->addConnection(s.port_id, d.port_id);
                    }
                    s.remaining -= flow;
                    d.remaining -= flow;
                }
                if (s.remaining <= kWireFlowEps) break;
            }
        }

        // Step 2b: Exact-match pass (clean 1-to-1 wires, preferring non-virtual pairs over direct source->sink)
        bool matchedExact = true;
        while (matchedExact) {
            matchedExact = false;
            size_t bestSi = supplies.size();
            size_t bestDi = demands.size();
            double bestRate = -1.0;
            bool bestIsDirectVirtualPair = true;

            for (size_t si = 0; si < supplies.size(); ++si) {
                if (supplies[si].remaining <= kWireFlowEps) continue;
                for (size_t di = 0; di < demands.size(); ++di) {
                    if (demands[di].remaining <= kWireFlowEps) continue;
                    const double diff = std::abs(supplies[si].remaining - demands[di].remaining);
                    const double tol = 1e-6 * std::max(1.0, demands[di].remaining);
                    if (diff > tol) continue;

                    const bool isVirtualPair = supplies[si].is_virtual && demands[di].is_virtual;
                    const bool better =
                        (bestSi == supplies.size()) ||
                        (!isVirtualPair && bestIsDirectVirtualPair) ||
                        (isVirtualPair == bestIsDirectVirtualPair && supplies[si].remaining > bestRate + 1e-9);
                    if (better) {
                        bestSi = si;
                        bestDi = di;
                        bestRate = supplies[si].remaining;
                        bestIsDirectVirtualPair = isVirtualPair;
                    }
                }
            }

            if (bestSi < supplies.size()) {
                if (!previewGraph->connectionExists(supplies[bestSi].port_id, demands[bestDi].port_id)) {
                    previewGraph->addConnection(supplies[bestSi].port_id, demands[bestDi].port_id);
                }
                const double flow = std::min(supplies[bestSi].remaining, demands[bestDi].remaining);
                supplies[bestSi].remaining -= flow;
                demands[bestDi].remaining -= flow;
                matchedExact = true;
            }
        }

        // Step 2c: Greedy spanning-forest allocation (<= m + n - 1 wires)
        while (true) {
            size_t bestSi = supplies.size();
            for (size_t si = 0; si < supplies.size(); ++si) {
                if (supplies[si].remaining <= kWireFlowEps) continue;
                if (bestSi == supplies.size() ||
                    supplies[si].remaining > supplies[bestSi].remaining + 1e-12 ||
                    (std::abs(supplies[si].remaining - supplies[bestSi].remaining) <= 1e-12 &&
                     supplies[si].port_id < supplies[bestSi].port_id)) {
                    bestSi = si;
                }
            }
            size_t bestDi = demands.size();
            for (size_t di = 0; di < demands.size(); ++di) {
                if (demands[di].remaining <= kWireFlowEps) continue;
                if (bestDi == demands.size() ||
                    demands[di].remaining > demands[bestDi].remaining + 1e-12 ||
                    (std::abs(demands[di].remaining - demands[bestDi].remaining) <= 1e-12 &&
                     demands[di].port_id < demands[bestDi].port_id)) {
                    bestDi = di;
                }
            }
            if (bestSi == supplies.size() || bestDi == demands.size()) {
                break;
            }
            if (!previewGraph->connectionExists(supplies[bestSi].port_id, demands[bestDi].port_id)) {
                previewGraph->addConnection(supplies[bestSi].port_id, demands[bestDi].port_id);
            }
            const double flow = std::min(supplies[bestSi].remaining, demands[bestDi].remaining);
            supplies[bestSi].remaining -= flow;
            demands[bestDi].remaining -= flow;
        }
    }

    // 4.5 WYSIWYG FactorySolver Verification & Minimal Pinning Loop (G9)
    auto previewSolver = std::make_unique<FactorySolver>();
    constexpr double kWysiwygRelTol = 1e-4;

    auto evaluatePreviewError = [&]() -> std::tuple<FactorySolver::SolverResultStatus, double, double> {
        const auto sr = previewSolver->solve(*previewGraph);
        double err = 0.0;
        double sinkSatisfaction = 0.0;
        double sinkTargetSum = 0.0;
        for (const auto& an : activeNodes) {
            const Node* n = previewGraph->getNode(an.node_id);
            const double solvedM = n ? n->machine_count : 0.0;
            err = std::max(err, std::abs(solvedM - an.lp_machines) / std::max(1.0, an.lp_machines));
        }
        for (const auto& as : activeSources) {
            const Port* p = previewGraph->getPort(as.port_id);
            const double solvedR = p ? p->rate : 0.0;
            err = std::max(err, std::abs(solvedR - as.lp_rate) / std::max(1.0, as.lp_rate));
        }
        for (const auto& sk : activeSinks) {
            const Port* p = previewGraph->getPort(sk.port_id);
            const double solvedR = p ? p->rate : 0.0;
            err = std::max(err, std::abs(solvedR - sk.target_rate) / std::max(1.0, sk.target_rate));
            sinkSatisfaction += solvedR;
            sinkTargetSum += sk.target_rate;
        }
        const double satRatio = (sinkTargetSum > kZeroEps) ? (sinkSatisfaction / sinkTargetSum) : 1.0;
        return {sr.status, err, satRatio};
    };

    auto [curStatus, maxRelErr, curSatRatio] = evaluatePreviewError();
    result.stats.wysiwyg_pin_iterations = 1;
    bool verified = (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol);

    auto capturePreviewSnapshot = [&]() -> PreviewSolvedSnapshot {
        PreviewSolvedSnapshot snap;
        snap.nodes.reserve(previewGraph->getNodes().size());
        for (const Node& n : previewGraph->getNodes()) {
            snap.nodes.emplace_back(n.id, n.crafts, n.machine_count);
        }
        snap.ports.reserve(previewGraph->getPorts().size());
        for (const Port& p : previewGraph->getPorts()) {
            snap.ports.emplace_back(p.id, p.rate, p.excess_rate);
        }
        snap.conns.reserve(previewGraph->getConnections().size());
        for (const Connection& c : previewGraph->getConnections()) {
            snap.conns.emplace_back(c.id, c.rate);
        }
        return snap;
    };
    auto restorePreviewSnapshot = [&](const PreviewSolvedSnapshot& snap) {
        for (const auto& [nid, crafts, mc] : snap.nodes) {
            if (Node* n = previewGraph->getNode(nid)) {
                n->crafts = crafts;
                n->machine_count = mc;
            }
        }
        for (const auto& [pid, rate, excess] : snap.ports) {
            if (Port* p = previewGraph->getPort(pid)) {
                p->rate = rate;
                p->excess_rate = excess;
            }
        }
        for (const auto& [cid, rate] : snap.conns) {
            if (Connection* c = previewGraph->getConnection(cid)) {
                c->rate = rate;
            }
        }
    };
    bool solverOutOfSyncAfterRollback = false;

    // Helper: try applying a pin; rollback immediately if it makes FactorySolver infeasible or
    // collapses target sink satisfaction (prevents FP conflicts between PUSH and LIMIT from
    // zeroing out the graph while still allowing multi-pin convergence).
    auto tryPortPin = [&](uint64_t portId, double val, ConstraintMode mode) -> bool {
        const Port* p = previewGraph->getPort(portId);
        if (!p) return false;
        const double prevVal = p->user_constraint;
        const ConstraintMode prevMode = p->constraint_mode;
        const std::string prevExpr = p->constraint_expr;
        const gamedata::RateUnit prevUnit = p->constraint_expr_unit;
        const PreviewSolvedSnapshot snap = capturePreviewSnapshot();

        previewGraph->setPortConstraint(portId, val, mode);
        const auto [newStatus, newErr, newSat] = evaluatePreviewError();
        ++result.stats.wysiwyg_pin_iterations;

        const bool collapsed = (curSatRatio > 0.5 && newSat < 0.99 * curSatRatio - 1e-4) ||
                               (curSatRatio <= 0.5 && newSat <= curSatRatio + 1e-4 && newErr >= maxRelErr - 1e-6);
        if (newStatus == FactorySolver::SolverResultStatus::SUCCESS && !collapsed) {
            curStatus = newStatus;
            maxRelErr = newErr;
            curSatRatio = newSat;
            solverOutOfSyncAfterRollback = false;
            ++result.stats.wysiwyg_pins_added;
            return true;
        }
        // Rollback conflicting pin in O(V+E) without paying a redundant FactorySolver solve
        if (!prevExpr.empty()) {
            previewGraph->setPortConstraintExpr(portId, prevExpr, prevUnit, prevMode);
        } else {
            previewGraph->setPortConstraint(portId, prevVal, prevMode);
        }
        restorePreviewSnapshot(snap);
        solverOutOfSyncAfterRollback = true;
        return false;
    };

    auto tryNodePin = [&](uint64_t nodeId, double val, ConstraintMode mode) -> bool {
        const Node* n = previewGraph->getNode(nodeId);
        if (!n) return false;
        const double prevVal = n->machine_constraint;
        const ConstraintMode prevMode = n->machine_constraint_mode;
        const std::string prevExpr = n->machine_constraint_expr;
        const PreviewSolvedSnapshot snap = capturePreviewSnapshot();

        previewGraph->setNodeMachineConstraint(nodeId, val, mode);
        const auto [newStatus, newErr, newSat] = evaluatePreviewError();
        ++result.stats.wysiwyg_pin_iterations;

        const bool collapsed = (curSatRatio > 0.5 && newSat < 0.99 * curSatRatio - 1e-4) ||
                               (curSatRatio <= 0.5 && newSat <= curSatRatio + 1e-4 && newErr >= maxRelErr - 1e-6);
        if (newStatus == FactorySolver::SolverResultStatus::SUCCESS && !collapsed) {
            curStatus = newStatus;
            maxRelErr = newErr;
            curSatRatio = newSat;
            solverOutOfSyncAfterRollback = false;
            ++result.stats.wysiwyg_pins_added;
            return true;
        }
        // Rollback conflicting pin in O(V+E) without paying a redundant FactorySolver solve
        if (!prevExpr.empty()) {
            previewGraph->setNodeMachineConstraintExpr(nodeId, prevExpr, prevMode);
        } else {
            previewGraph->setNodeMachineConstraint(nodeId, prevVal, prevMode);
        }
        restorePreviewSnapshot(snap);
        solverOutOfSyncAfterRollback = true;
        return false;
    };

    // Per-state failed-rollback tracking: reset whenever any pin succeeds so previously
    // rolled-back candidates can retry once another pin resolves coupled degrees of freedom.
    std::vector<uint8_t> srcFailedSincePin(activeSources.size(), 0);
    std::vector<uint8_t> nodeOverFailedSincePin(activeNodes.size(), 0);
    std::vector<uint8_t> nodeUnderFailedSincePin(activeNodes.size(), 0);
    auto resetFailedRetries = [&]() {
        std::fill(srcFailedSincePin.begin(), srcFailedSincePin.end(), 0);
        std::fill(nodeOverFailedSincePin.begin(), nodeOverFailedSincePin.end(), 0);
        std::fill(nodeUnderFailedSincePin.begin(), nodeUnderFailedSincePin.end(), 0);
    };

    constexpr double kLimitPinHeadroom = 1.0 + 1e-5;
    constexpr size_t kMaxRollbackTrialsPerPriority = 8;
    constexpr size_t kMaxBatchPins = 8;
    const bool enableBatchPins = (activeNodes.size() >= 32);

    auto tryBatchPortPins = [&](const std::vector<std::tuple<uint64_t, double, ConstraintMode>>& batch) -> bool {
        if (batch.size() < 2) return false;
        struct PrevPortState {
            uint64_t port_id = 0;
            double val = 0.0;
            ConstraintMode mode = ConstraintMode::LIMIT;
            std::string expr;
            gamedata::RateUnit unit = gamedata::RateUnit::PerSecond;
        };
        std::vector<PrevPortState> prevs;
        prevs.reserve(batch.size());
        const PreviewSolvedSnapshot snap = capturePreviewSnapshot();
        for (const auto& [portId, val, mode] : batch) {
            const Port* p = previewGraph->getPort(portId);
            if (!p) continue;
            prevs.push_back(PrevPortState{
                portId, p->user_constraint, p->constraint_mode, p->constraint_expr, p->constraint_expr_unit
            });
            previewGraph->setPortConstraint(portId, val, mode);
        }
        if (prevs.size() < 2) {
            for (const auto& st : prevs) {
                if (!st.expr.empty()) previewGraph->setPortConstraintExpr(st.port_id, st.expr, st.unit, st.mode);
                else previewGraph->setPortConstraint(st.port_id, st.val, st.mode);
            }
            return false;
        }
        const auto [newStatus, newErr, newSat] = evaluatePreviewError();
        ++result.stats.wysiwyg_pin_iterations;

        const bool collapsed = (curSatRatio > 0.5 && newSat < 0.99 * curSatRatio - 1e-4) ||
                               (curSatRatio <= 0.5 && newSat <= curSatRatio + 1e-4 && newErr >= maxRelErr - 1e-6);
        if (newStatus == FactorySolver::SolverResultStatus::SUCCESS && !collapsed) {
            curStatus = newStatus;
            maxRelErr = newErr;
            curSatRatio = newSat;
            solverOutOfSyncAfterRollback = false;
            result.stats.wysiwyg_pins_added += prevs.size();
            return true;
        }
        for (const auto& st : prevs) {
            if (!st.expr.empty()) previewGraph->setPortConstraintExpr(st.port_id, st.expr, st.unit, st.mode);
            else previewGraph->setPortConstraint(st.port_id, st.val, st.mode);
        }
        restorePreviewSnapshot(snap);
        solverOutOfSyncAfterRollback = true;
        return false;
    };

    auto tryBatchNodePins = [&](const std::vector<std::tuple<uint64_t, double, ConstraintMode>>& batch) -> bool {
        if (batch.size() < 2) return false;
        struct PrevNodeState {
            uint64_t node_id = 0;
            double val = 0.0;
            ConstraintMode mode = ConstraintMode::LIMIT;
            std::string expr;
        };
        std::vector<PrevNodeState> prevs;
        prevs.reserve(batch.size());
        const PreviewSolvedSnapshot snap = capturePreviewSnapshot();
        for (const auto& [nodeId, val, mode] : batch) {
            const Node* n = previewGraph->getNode(nodeId);
            if (!n) continue;
            prevs.push_back(PrevNodeState{
                nodeId, n->machine_constraint, n->machine_constraint_mode, n->machine_constraint_expr
            });
            previewGraph->setNodeMachineConstraint(nodeId, val, mode);
        }
        if (prevs.size() < 2) {
            for (const auto& st : prevs) {
                if (!st.expr.empty()) previewGraph->setNodeMachineConstraintExpr(st.node_id, st.expr, st.mode);
                else previewGraph->setNodeMachineConstraint(st.node_id, st.val, st.mode);
            }
            return false;
        }
        const auto [newStatus, newErr, newSat] = evaluatePreviewError();
        ++result.stats.wysiwyg_pin_iterations;

        const bool collapsed = (curSatRatio > 0.5 && newSat < 0.99 * curSatRatio - 1e-4) ||
                               (curSatRatio <= 0.5 && newSat <= curSatRatio + 1e-4 && newErr >= maxRelErr - 1e-6);
        if (newStatus == FactorySolver::SolverResultStatus::SUCCESS && !collapsed) {
            curStatus = newStatus;
            maxRelErr = newErr;
            curSatRatio = newSat;
            solverOutOfSyncAfterRollback = false;
            result.stats.wysiwyg_pins_added += prevs.size();
            return true;
        }
        for (const auto& st : prevs) {
            if (!st.expr.empty()) previewGraph->setNodeMachineConstraintExpr(st.node_id, st.expr, st.mode);
            else previewGraph->setNodeMachineConstraint(st.node_id, st.val, st.mode);
        }
        restorePreviewSnapshot(snap);
        solverOutOfSyncAfterRollback = true;
        return false;
    };

    const size_t maxWysiwygPins = std::clamp<size_t>(
        activeNodes.size() / 2 + kMaxWysiwygIterations, kMaxWysiwygIterations, 160);
    const absl::Time tPinLoopStart = absl::Now();

    // Never spin adding pins onto an already-infeasible preview graph (tightening constraints
    // can never restore feasibility). Scale pin budget with graph size while keeping a bounded
    // wall-clock guard so large 250+ node cyclic chains converge cleanly.
    for (size_t iter = 0;
         !verified && curStatus == FactorySolver::SolverResultStatus::SUCCESS && iter < maxWysiwygPins;
         ++iter) {
        if (iter >= kMaxWysiwygIterations &&
            absl::ToDoubleMilliseconds(absl::Now() - tPinLoopStart) > 6000.0) {
            break;
        }
        if (isCancelled(cancelFlag)) {
            result.status = GeneratorStatus::Cancelled;
            finalizeTiming();
            return false;
        }

        // Apply minimal pin(s) to resolve parallel-branch degrees of freedom
        bool appliedPin = false;

        // Priority 1: Under-utilized ResourceSource -> pin TARGET at lp_rate (avoids PUSH's
        // downstream no_overflow_ports lock, which conflicts with unavoidable byproducts).
        // Also allows upgrading an earlier LIMIT pin to TARGET if later pins shifted flow downward.
        if (enableBatchPins) {
            std::vector<size_t> p1BatchIdx;
            std::vector<std::tuple<uint64_t, double, ConstraintMode>> p1Batch;
            for (size_t si = 0; si < activeSources.size() && p1Batch.size() < kMaxBatchPins; ++si) {
                const auto& as = activeSources[si];
                if (as.pinned_target || srcFailedSincePin[si]) continue;
                const Port* p = previewGraph->getPort(as.port_id);
                const double solvedR = p ? p->rate : 0.0;
                if (as.lp_rate - solvedR > kWysiwygRelTol * std::max(1.0, as.lp_rate)) {
                    p1BatchIdx.push_back(si);
                    p1Batch.emplace_back(as.port_id, as.lp_rate, ConstraintMode::TARGET);
                }
            }
            if (p1Batch.size() >= 2 && tryBatchPortPins(p1Batch)) {
                for (size_t si : p1BatchIdx) activeSources[si].pinned_target = true;
                resetFailedRetries();
                appliedPin = true;
            }
        }
        if (!appliedPin) {
            for (size_t si = 0; si < activeSources.size(); ++si) {
                auto& as = activeSources[si];
                if (as.pinned_target || srcFailedSincePin[si]) continue;
                const Port* p = previewGraph->getPort(as.port_id);
                const double solvedR = p ? p->rate : 0.0;
                if (as.lp_rate - solvedR > kWysiwygRelTol * std::max(1.0, as.lp_rate)) {
                    if (tryPortPin(as.port_id, as.lp_rate, ConstraintMode::TARGET) ||
                        tryPortPin(as.port_id, as.lp_rate, ConstraintMode::PUSH)) {
                        as.pinned_target = true;
                        resetFailedRetries();
                        appliedPin = true;
                        break;
                    }
                    srcFailedSincePin[si] = 1;
                }
            }
        }
        if (appliedPin) {
            if (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol) {
                verified = true;
                break;
            }
            continue;
        }

        // Priority 2: Over-utilized ResourceSource -> cap with LIMIT at lp_rate (+tiny FP headroom)
        if (enableBatchPins) {
            std::vector<size_t> p2BatchIdx;
            std::vector<std::tuple<uint64_t, double, ConstraintMode>> p2Batch;
            for (size_t si = 0; si < activeSources.size() && p2Batch.size() < kMaxBatchPins; ++si) {
                const auto& as = activeSources[si];
                if (as.pinned_limit || as.pinned_target || srcFailedSincePin[si]) continue;
                const Port* p = previewGraph->getPort(as.port_id);
                const double solvedR = p ? p->rate : 0.0;
                if (solvedR - as.lp_rate > kWysiwygRelTol * std::max(1.0, as.lp_rate)) {
                    p2BatchIdx.push_back(si);
                    p2Batch.emplace_back(as.port_id, as.lp_rate * kLimitPinHeadroom, ConstraintMode::LIMIT);
                }
            }
            if (p2Batch.size() >= 2 && tryBatchPortPins(p2Batch)) {
                for (size_t si : p2BatchIdx) activeSources[si].pinned_limit = true;
                resetFailedRetries();
                appliedPin = true;
            }
        }
        if (!appliedPin) {
            for (size_t si = 0; si < activeSources.size(); ++si) {
                auto& as = activeSources[si];
                if (as.pinned_limit || as.pinned_target || srcFailedSincePin[si]) continue;
                const Port* p = previewGraph->getPort(as.port_id);
                const double solvedR = p ? p->rate : 0.0;
                if (solvedR - as.lp_rate > kWysiwygRelTol * std::max(1.0, as.lp_rate)) {
                    if (tryPortPin(as.port_id, as.lp_rate * kLimitPinHeadroom, ConstraintMode::LIMIT)) {
                        as.pinned_limit = true;
                        resetFailedRetries();
                        appliedPin = true;
                        break;
                    }
                    srcFailedSincePin[si] = 1;
                }
            }
        }
        if (appliedPin) {
            if (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol) {
                verified = true;
                break;
            }
            continue;
        }

        // Priority 3: Over-utilized recipe nodes -> cap with LIMIT machine constraint (try top-K descending)
        std::vector<std::pair<double, size_t>> overCands;
        for (size_t i = 0; i < activeNodes.size(); ++i) {
            if (activeNodes[i].pinned_limit || activeNodes[i].pinned_target || nodeOverFailedSincePin[i]) continue;
            const Node* n = previewGraph->getNode(activeNodes[i].node_id);
            const double solvedM = n ? n->machine_count : 0.0;
            const double overRel = (solvedM - activeNodes[i].lp_machines) / std::max(1.0, activeNodes[i].lp_machines);
            if (overRel > kWysiwygRelTol) {
                overCands.emplace_back(overRel, i);
            }
        }
        std::sort(overCands.begin(), overCands.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });
        if (enableBatchPins && overCands.size() >= 2) {
            std::unordered_set<uint32_t> batchRes;
            std::vector<size_t> p3BatchIdx;
            std::vector<std::tuple<uint64_t, double, ConstraintMode>> p3Batch;
            for (const auto& [_, idx] : overCands) {
                if (p3Batch.size() >= kMaxBatchPins) break;
                const auto& cand = candidates[activeNodes[idx].cand_idx];
                bool disjoint = true;
                for (const auto& [r, _a] : cand.in_amounts) {
                    if (batchRes.count(r) > 0) { disjoint = false; break; }
                }
                if (disjoint) {
                    for (const auto& [r, _a] : cand.out_amounts) {
                        if (batchRes.count(r) > 0) { disjoint = false; break; }
                    }
                }
                if (!disjoint) continue;
                for (const auto& [r, _a] : cand.in_amounts) batchRes.insert(r);
                for (const auto& [r, _a] : cand.out_amounts) batchRes.insert(r);
                p3BatchIdx.push_back(idx);
                p3Batch.emplace_back(
                    activeNodes[idx].node_id,
                    activeNodes[idx].lp_machines * kLimitPinHeadroom,
                    ConstraintMode::LIMIT);
            }
            if (p3Batch.size() >= 2 && tryBatchNodePins(p3Batch)) {
                for (size_t idx : p3BatchIdx) activeNodes[idx].pinned_limit = true;
                resetFailedRetries();
                appliedPin = true;
            }
        }
        if (!appliedPin) {
            for (size_t ti = 0; ti < overCands.size() && ti < kMaxRollbackTrialsPerPriority; ++ti) {
                const size_t idx = overCands[ti].second;
                if (tryNodePin(activeNodes[idx].node_id,
                               activeNodes[idx].lp_machines * kLimitPinHeadroom,
                               ConstraintMode::LIMIT)) {
                    activeNodes[idx].pinned_limit = true;
                    resetFailedRetries();
                    appliedPin = true;
                    break;
                }
                nodeOverFailedSincePin[idx] = 1;
            }
        }
        if (appliedPin) {
            if (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol) {
                verified = true;
                break;
            }
            continue;
        }

        // Priority 4: Under-utilized recipe nodes -> pin TARGET machine constraint (try top-K descending).
        // Allows upgrading an earlier LIMIT pin to TARGET if later pins shifted balance downward.
        std::vector<std::pair<double, size_t>> underCands;
        for (size_t i = 0; i < activeNodes.size(); ++i) {
            if (activeNodes[i].pinned_target || nodeUnderFailedSincePin[i]) continue;
            const Node* n = previewGraph->getNode(activeNodes[i].node_id);
            const double solvedM = n ? n->machine_count : 0.0;
            const double underRel = (activeNodes[i].lp_machines - solvedM) / std::max(1.0, activeNodes[i].lp_machines);
            if (underRel > kWysiwygRelTol) {
                underCands.emplace_back(underRel, i);
            }
        }
        std::sort(underCands.begin(), underCands.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });
        if (enableBatchPins && underCands.size() >= 2) {
            std::unordered_set<uint32_t> batchRes;
            std::vector<size_t> p4BatchIdx;
            std::vector<std::tuple<uint64_t, double, ConstraintMode>> p4Batch;
            for (const auto& [_, idx] : underCands) {
                if (p4Batch.size() >= kMaxBatchPins) break;
                const auto& cand = candidates[activeNodes[idx].cand_idx];
                bool disjoint = true;
                for (const auto& [r, _a] : cand.in_amounts) {
                    if (batchRes.count(r) > 0) { disjoint = false; break; }
                }
                if (disjoint) {
                    for (const auto& [r, _a] : cand.out_amounts) {
                        if (batchRes.count(r) > 0) { disjoint = false; break; }
                    }
                }
                if (!disjoint) continue;
                for (const auto& [r, _a] : cand.in_amounts) batchRes.insert(r);
                for (const auto& [r, _a] : cand.out_amounts) batchRes.insert(r);
                p4BatchIdx.push_back(idx);
                p4Batch.emplace_back(
                    activeNodes[idx].node_id,
                    activeNodes[idx].lp_machines,
                    ConstraintMode::TARGET);
            }
            if (p4Batch.size() >= 2 && tryBatchNodePins(p4Batch)) {
                for (size_t idx : p4BatchIdx) activeNodes[idx].pinned_target = true;
                resetFailedRetries();
                appliedPin = true;
            }
        }
        if (!appliedPin) {
            for (size_t ti = 0; ti < underCands.size() && ti < kMaxRollbackTrialsPerPriority; ++ti) {
                const size_t idx = underCands[ti].second;
                if (tryNodePin(activeNodes[idx].node_id, activeNodes[idx].lp_machines, ConstraintMode::TARGET)) {
                    activeNodes[idx].pinned_target = true;
                    resetFailedRetries();
                    appliedPin = true;
                    break;
                }
                nodeUnderFailedSincePin[idx] = 1;
            }
        }
        if (appliedPin) {
            if (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol) {
                verified = true;
                break;
            }
            continue;
        }

        if (!appliedPin) {
            break;
        }
    }

    if (solverOutOfSyncAfterRollback) {
        const auto [syncStatus, syncErr, syncSat] = evaluatePreviewError();
        (void)syncSat;
        curStatus = syncStatus;
        maxRelErr = syncErr;
        verified = (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol);
    }

    // Post-WYSIWYG zero-machine ghost cleanup: if FactorySolver solved any recipe node to
    // identically zero flow (<= 1e-9 machines and crafts) AND none of its outgoing wires feed
    // an active downstream node (preventing any unwired-input creation), remove those truly
    // dead ghost nodes cleanly.
    if (verified) {
        std::unordered_set<uint64_t> activeNodeIdSet;
        for (const auto& an : activeNodes) {
            const Node* n = previewGraph->getNode(an.node_id);
            if (n && (n->machine_count > kZeroEps || n->crafts > kZeroEps)) {
                activeNodeIdSet.insert(an.node_id);
            }
        }
        std::unordered_set<uint64_t> feedsActiveNode;
        for (const Connection& c : previewGraph->getConnections()) {
            const Port* fp = previewGraph->getPort(c.from_port);
            const Port* tp = previewGraph->getPort(c.to_port);
            if (fp && tp && activeNodeIdSet.count(tp->node_id) > 0) {
                feedsActiveNode.insert(fp->node_id);
            }
        }
        std::vector<uint64_t> deadNodeIds;
        for (const auto& an : activeNodes) {
            const Node* n = previewGraph->getNode(an.node_id);
            if (n && n->machine_count <= kZeroEps && n->crafts <= kZeroEps &&
                feedsActiveNode.count(an.node_id) == 0) {
                deadNodeIds.push_back(an.node_id);
            }
        }
        if (!deadNodeIds.empty()) {
            std::unordered_set<uint64_t> deadSet(deadNodeIds.begin(), deadNodeIds.end());
            for (uint64_t nid : deadNodeIds) {
                previewGraph->removeNode(nid);
            }
            activeNodes.erase(
                std::remove_if(activeNodes.begin(), activeNodes.end(),
                               [&](const ActiveNodeInfo& an) { return deadSet.count(an.node_id) > 0; }),
                activeNodes.end());
            // Remove any now-unconnected ResourceSource terminals
            std::unordered_set<uint64_t> deadSrcSet;
            for (const auto& as : activeSources) {
                bool hasConn = false;
                for (const Connection& c : previewGraph->getConnections()) {
                    if (c.from_port == as.port_id) {
                        hasConn = true;
                        break;
                    }
                }
                if (!hasConn) {
                    previewGraph->removeNode(as.node_id);
                    deadSrcSet.insert(as.node_id);
                }
            }
            if (!deadSrcSet.empty()) {
                activeSources.erase(
                    std::remove_if(activeSources.begin(), activeSources.end(),
                                   [&](const ActiveSourceInfo& as) { return deadSrcSet.count(as.node_id) > 0; }),
                    activeSources.end());
            }
            const auto [postStatus, postErr, postSat] = evaluatePreviewError();
            (void)postSat;
            curStatus = postStatus;
            maxRelErr = postErr;
            verified = (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol);
        }
    }

    result.wysiwyg_verified = verified;
    result.wysiwyg_max_rel_error = maxRelErr;
    result.stats.synthesize_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tSynthStart);

    // 4.6 Auto-Layout Pass (anchored at (0, 0))
    const absl::Time tLayoutStart = absl::Now();
    AutoLayoutOptions layoutOpts = req.layout_options;
    layoutOpts.preserve_centroid = false;

    const AutoLayoutResult layoutRes =
        computeGraphAutoLayout(*previewGraph, previewSolver.get(), layoutOpts);

    for (const auto& [key, pos] : layoutRes.item_positions) {
        if (key.kind == LayoutItemKind::RealNode) {
            previewGraph->setNodePosition(key.id, pos);
        }
    }
    for (const auto& [ekey, wps] : layoutRes.edge_waypoints) {
        if (!ekey.is_crossing) {
            previewGraph->setConnectionWaypoints(ekey.connection_id, wps);
            previewGraph->setConnectionLabelWaypoint(ekey.connection_id, std::nullopt);
        }
    }
    result.preview_bounding_box = layoutRes.bounding_box;
    result.stats.layout_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tLayoutStart);

    // 4.7 Populate Summary Vectors
    result.active_recipes.reserve(activeNodes.size());
    double totalMachines = 0.0;
    double totalBuiltMachines = 0.0;
    for (const auto& an : activeNodes) {
        const auto& cand = candidates[an.cand_idx];
        const Node* n = previewGraph->getNode(an.node_id);
        const double solvedM = n ? n->machine_count : an.lp_machines;
        const double solvedC = n ? n->crafts : an.lp_crafts;
        totalMachines += solvedM;
        if (solvedM > kZeroEps) {
            totalBuiltMachines += std::max(1.0, std::ceil(std::max(0.0, solvedM - 1e-6)));
        }
        result.active_recipes.push_back(GeneratorActiveRecipeSummary{
            cand.recipe_idx,
            pkg->recipes[cand.recipe_idx].id,
            cand.machine_id,
            solvedC,
            solvedM,
            an.node_id
        });
    }
    result.total_machines = totalMachines;
    result.total_built_machines = totalBuiltMachines;
    result.stats.active_recipes = result.active_recipes.size();

    // Used external inputs + extractor outputs
    std::map<uint32_t, double> usedInputsMap;
    for (const auto& as : activeSources) {
        usedInputsMap[as.res_idx] += as.lp_rate;
    }
    if (req.include_extractor_nodes) {
        for (const auto& an : activeNodes) {
            const auto& cand = candidates[an.cand_idx];
            if (!cand.is_extractor && !index.isExtractorRecipe(cand.recipe_idx)) continue;
            for (const auto& [resIdx, amt] : cand.out_amounts) {
                if (isTargetRes[resIdx]) continue;
                usedInputsMap[resIdx] += amt * an.lp_crafts;
            }
        }
    }
    for (const auto& [resIdx, rate] : usedInputsMap) {
        if (rate <= kZeroEps) continue;
        result.used_inputs.push_back(GeneratorResourceRate{
            pkg->resources[resIdx].id, rate, index.isNaturalRaw(resIdx)
        });
    }

    for (const auto& t : targets) {
        const bool isCoProd = (t.mode == GeneratorTargetMode::CoProduct);
        double prodRate = t.rate_per_s;
        if (isCoProd) {
            const int32_t slot = resToConeSlot[t.res_idx];
            prodRate = (slot >= 0) ? sSol[static_cast<size_t>(slot)] : 0.0;
        }
        result.produced_targets.push_back(GeneratorResourceRate{
            t.res_id, prodRate, index.isNaturalRaw(t.res_idx), isCoProd
        });
    }

    for (size_t c = 0; c < numConeRes; ++c) {
        if (sSol[c] <= kZeroEps) continue;
        const uint32_t resIdx = coneResources[c];
        if (isCoProductTargetRes[resIdx]) continue;
        result.excess_byproducts.push_back(GeneratorResourceRate{
            pkg->resources[resIdx].id, sSol[c], index.isNaturalRaw(resIdx), false
        });
    }

    if (previewSolver) {
        result.total_metrics = previewSolver->getTotals();
    }

    result.preview_graph = std::move(previewGraph);
    result.preview_solver = std::move(previewSolver);
    result.status = GeneratorStatus::Success;
    finalizeTiming();
    return true;
}

} // namespace generator_detail
