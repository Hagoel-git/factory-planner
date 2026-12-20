#include "ProjectMigrator.h"

#include <algorithm>
#include <cctype>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <absl/log/log.h>
#include <nlohmann/json.hpp>

#include "core/data/NodeEvaluator.h"
#include "core/graph/FactorySolver.h"

namespace {

bool isInputSlotKey(std::string_view slotKey) {
    return slotKey.rfind("in:", 0) == 0 || slotKey.rfind("xin:", 0) == 0;
}

std::string formatNodeSubgraphPath(const FactoryGraph& graph, uint64_t subgraphId) {
    if (subgraphId == kRootSubgraphId) {
        return "Root";
    }
    const std::string subPath = graph.formatSubgraphPath(subgraphId);
    return subPath.empty() ? "Root" : ("Root / " + subPath);
}

std::string inferSourcePortResource(const FactoryGraph& source, uint64_t portId) {
    const Port* p = source.getPort(portId);
    if (!p) return {};
    if (!p->resource_key.empty()) {
        return p->resource_key;
    }
    const auto conns = source.getConnectionsForPort(portId);
    for (const Connection* c : conns) {
        if (!c) continue;
        const uint64_t peerPortId = (c->from_port == portId) ? c->to_port : c->from_port;
        if (const Port* peer = source.getPort(peerPortId); peer && !peer->resource_key.empty()) {
            return peer->resource_key;
        }
    }
    for (const Connection* c : conns) {
        if (c && !c->resource_key.empty()) {
            return c->resource_key;
        }
    }
    return {};
}

struct SourcePortBaseline {
    uint64_t port_id = 0;
    std::string slot_key;
    std::string raw_resource;
    bool is_input = true;
};

struct SourceNodeBaseline {
    uint64_t id = 0;
    uint64_t subgraph_id = kRootSubgraphId;
    NodeKind kind = NodeKind::Recipe;
    std::string name;
    std::string subgraph_path;
    bool was_unresolved = false;
    std::string raw_recipe_key;
    std::string raw_machine_key;
    std::string raw_virtual_res_key;
    std::unordered_map<std::string, SourcePortBaseline> ports_by_slot;
    size_t stored_slot_count = 0;
};

std::string resolveTargetPreferredMachine(const std::vector<std::string>& allowedMachines,
                                          const std::vector<std::string>& preferredMachines) {
    if (allowedMachines.empty()) return {};
    for (const auto& pref : preferredMachines) {
        if (std::find(allowedMachines.begin(), allowedMachines.end(), pref) != allowedMachines.end()) {
            return pref;
        }
    }
    return allowedMachines[0];
}

} // namespace

bool MigrationReport::hasErrors() const {
    if (newly_unresolved_nodes > 0) return true;
    for (const auto& w : broken_wires) {
        if (w.state == WireState::INVALID) return true;
    }
    for (const auto& p : problems) {
        if (p.severity == ProblemSeverity::Error) return true;
    }
    return false;
}

bool MigrationReport::hasWarnings() const {
    if (game_id_changed) return true;
    if (!remapped_ports.empty()) return true;
    if (!machine_fallbacks.empty()) return true;
    if (!broken_wires.empty()) return true;
    if (removed_port_slots > 0) return true;
    if (unknown_params_preserved > 0 || unknown_globals_preserved > 0) return true;
    if (preferred_machines_dropped > 0) return true;
    if (!warnings.empty()) return true;
    for (const auto& p : problems) {
        if (p.severity == ProblemSeverity::Warning) return true;
    }
    return false;
}

std::string ProjectMigrator::sanitizeFilenameToken(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    bool lastWasUnderscore = false;
    for (unsigned char ch : raw) {
        const bool ok = std::isalnum(ch) || ch == '.' || ch == '-' || ch == '_';
        if (ok) {
            out.push_back(static_cast<char>(ch));
            lastWasUnderscore = (ch == '_');
        } else if (!lastWasUnderscore && !out.empty()) {
            out.push_back('_');
            lastWasUnderscore = true;
        }
    }
    while (!out.empty() && (out.back() == '_' || out.back() == '.' || out.back() == '-')) {
        out.pop_back();
    }
    while (!out.empty() && (out.front() == '_' || out.front() == '.')) {
        out.erase(out.begin());
    }
    return out;
}

std::filesystem::path ProjectMigrator::buildBackupPath(const std::filesystem::path& projectPath,
                                                       std::string_view sourceDataVersion) {
    if (projectPath.empty()) return {};
    const std::filesystem::path parent = projectPath.parent_path();
    const std::string stem = projectPath.stem().string();
    const std::string ext = projectPath.extension().string();
    const std::string verTok = sanitizeFilenameToken(sourceDataVersion);

    const std::string baseName = verTok.empty()
        ? (stem + ext + ".bak")
        : (stem + "." + verTok + ext + ".bak");

    std::error_code ec;
    std::filesystem::path candidate = parent / baseName;
    if (!std::filesystem::exists(candidate, ec)) {
        return candidate;
    }
    for (int suffix = 1; suffix < 10000; ++suffix) {
        std::filesystem::path numbered = parent / (baseName + "." + std::to_string(suffix));
        ec.clear();
        if (!std::filesystem::exists(numbered, ec)) {
            return numbered;
        }
    }
    return candidate;
}

std::filesystem::path ProjectMigrator::buildCopyDefaultPath(const std::filesystem::path& projectPath,
                                                            std::string_view targetDataVersion) {
    const std::string stem = projectPath.empty() ? std::string("Factory") : projectPath.stem().string();
    const std::string ext = (projectPath.empty() || projectPath.extension().empty())
        ? std::string(".fpp")
        : projectPath.extension().string();
    const std::string verTok = sanitizeFilenameToken(targetDataVersion);
    const std::string fileName = verTok.empty()
        ? (stem + "_migrated" + ext)
        : (stem + "_" + verTok + ext);
    return projectPath.empty() ? std::filesystem::path(fileName) : (projectPath.parent_path() / fileName);
}

MigrationResult ProjectMigrator::migrate(const FactoryGraph& source,
                                         std::shared_ptr<const GameData> targetGameData,
                                         const MigrationOptions& options) {
    MigrationResult result;
    MigrationReport& report = result.report;

    if (!targetGameData) {
        result.error = "Target game data package is null.";
        return result;
    }

    targetGameData = FactoryGraph::ensureSharedGameData(std::move(targetGameData));
    const GameData& srcGd = source.getGameData();
    const GameData& tgtGd = *targetGameData;

    report.source_game_id = srcGd.game.id;
    report.source_game_name = srcGd.game.name.empty() ? srcGd.game.id : srcGd.game.name;
    report.source_data_version = srcGd.game.data_version;
    report.target_game_id = tgtGd.game.id;
    report.target_game_name = tgtGd.game.name.empty() ? tgtGd.game.id : tgtGd.game.name;
    report.target_data_version = tgtGd.game.data_version;
    report.game_id_changed =
        (!srcGd.game.id.empty() && !tgtGd.game.id.empty() && srcGd.game.id != tgtGd.game.id);

    if (report.game_id_changed && !options.allow_different_game_id) {
        result.error = "Target game ID '" + tgtGd.game.id +
                       "' does not match project game ID '" + srcGd.game.id + "'.";
        return result;
    }

    // 1. Capture source baselines
    std::unordered_map<uint64_t, SourceNodeBaseline> sourceBaselines;
    sourceBaselines.reserve(source.getNodes().size());
    for (const Node& n : source.getNodes()) {
        SourceNodeBaseline base;
        base.id = n.id;
        base.subgraph_id = n.subgraph_id;
        base.kind = n.kind;
        base.name = n.name;
        base.subgraph_path = formatNodeSubgraphPath(source, n.subgraph_id);
        base.was_unresolved = n.is_unresolved;
        base.raw_recipe_key = n.selected_recipe_key;
        base.raw_machine_key = n.machine_key;
        base.raw_virtual_res_key = n.virtual_resource_key;

        for (uint64_t pid : n.input_ports) {
            if (const Port* p = source.getPort(pid); p && !p->slot_key.empty()) {
                base.ports_by_slot[p->slot_key] = SourcePortBaseline{
                    pid, p->slot_key, inferSourcePortResource(source, pid), true
                };
            }
        }
        for (uint64_t pid : n.output_ports) {
            if (const Port* p = source.getPort(pid); p && !p->slot_key.empty()) {
                base.ports_by_slot[p->slot_key] = SourcePortBaseline{
                    pid, p->slot_key, inferSourcePortResource(source, pid), false
                };
            }
        }
        base.stored_slot_count = base.ports_by_slot.size();
        sourceBaselines.emplace(n.id, std::move(base));
    }

    // 2. Serialize source graph
    nlohmann::json graphJson = source.serialize();
    if (report.game_id_changed && options.allow_different_game_id) {
        if (!graphJson.contains("game") || !graphJson["game"].is_object()) {
            graphJson["game"] = nlohmann::json::object();
        }
        graphJson["game"]["id"] = tgtGd.game.id;
    }

    // 3. Resolve preferred_machines via target pack aliases & drop removed ones
    std::vector<std::string> resolvedPrefMachines;
    if (graphJson.contains("preferred_machines") && graphJson["preferred_machines"].is_array()) {
        std::unordered_set<std::string> seenPref;
        nlohmann::json newPrefJson = nlohmann::json::array();
        for (const auto& item : graphJson["preferred_machines"]) {
            if (!item.is_string()) continue;
            const std::string rawId = item.get<std::string>();
            const std::string resolvedId = tgtGd.resolveMachineId(rawId);
            if (resolvedId.empty()) {
                ++report.preferred_machines_dropped;
                continue;
            }
            if (resolvedId != rawId) {
                ++report.preferred_machines_aliased;
            }
            if (seenPref.insert(resolvedId).second) {
                resolvedPrefMachines.push_back(resolvedId);
                newPrefJson.push_back(resolvedId);
            }
        }
        graphJson["preferred_machines"] = std::move(newPrefJson);
    }

    // Pre-resolve target project globals so dynamic res_expr ports can be evaluated during M2 rescue.
    std::unordered_map<std::string, gamedata::ParamValue> targetGlobalValues;
    if (graphJson.contains("globals") && graphJson["globals"].is_object()) {
        for (auto it = graphJson["globals"].begin(); it != graphJson["globals"].end(); ++it) {
            const gamedata::ParameterDef* gdef = tgtGd.findGlobal(it.key());
            if (!gdef) continue;
            if (gdef->type == gamedata::ParameterType::Number ||
                gdef->type == gamedata::ParameterType::Int) {
                if (it.value().is_string()) {
                    const auto res = expr::evalUserMathExpr(expr::trimMathExpr(it.value().get<std::string>()));
                    if (res.ok) {
                        targetGlobalValues[it.key()] = gamedata::ParamValue::number(res.value);
                    }
                } else if (it.value().is_number()) {
                    const double d = it.value().get<double>();
                    if (std::isfinite(d)) {
                        targetGlobalValues[it.key()] = gamedata::ParamValue::number(d);
                    }
                }
            } else if (auto pv = gamedata::ParamValue::fromJson(it.value())) {
                targetGlobalValues[it.key()] = std::move(*pv);
            }
        }
    }
    const gamedata::ResolvedGlobals targetResolvedGlobals =
        gamedata::resolveProjectGlobals(tgtGd, targetGlobalValues);

    // 4. M2 Reordered-port rescue pre-pass on serialized nodes JSON
    if (options.remap_reordered_ports &&
        graphJson.contains("nodes") && graphJson["nodes"].is_array()) {
        for (auto& nodeJson : graphJson["nodes"]) {
            if (!nodeJson.is_object()) continue;
            const NodeKind kind = (nodeJson.contains("kind") && nodeJson["kind"].is_string())
                ? nodeKindFromString(nodeJson["kind"].get<std::string>())
                : NodeKind::Recipe;
            if (kind != NodeKind::Recipe) continue;
            if (!nodeJson.contains("ports") || !nodeJson["ports"].is_object()) continue;

            const uint64_t nodeId = nodeJson.value("id", static_cast<uint64_t>(-1));
            const auto baseIt = sourceBaselines.find(nodeId);
            if (baseIt == sourceBaselines.end()) continue;
            const SourceNodeBaseline& base = baseIt->second;

            const std::string rawRecipeKey = nodeJson.contains("recipe")
                ? nodeJson.value("recipe", "")
                : nodeJson.value("selected_recipe_key", "");
            const std::string rawMachineKey = nodeJson.value("machine", "");

            const std::string resolvedRecipeKey = tgtGd.resolveRecipeId(rawRecipeKey);
            const std::string resolvedMachKey = rawMachineKey.empty()
                ? std::string{}
                : tgtGd.resolveMachineId(rawMachineKey);
            if (resolvedRecipeKey.empty() || (!rawMachineKey.empty() && resolvedMachKey.empty())) {
                continue; // Unresolved node; preserve stored ports verbatim
            }

            const gamedata::Recipe* targetRecipe = tgtGd.findRecipe(resolvedRecipeKey);
            if (!targetRecipe) continue;

            std::string effectiveMachKey;
            if (!targetRecipe->compatible_machine_ids.empty()) {
                const bool machValid = !resolvedMachKey.empty() &&
                    std::find(targetRecipe->compatible_machine_ids.begin(),
                              targetRecipe->compatible_machine_ids.end(),
                              resolvedMachKey) != targetRecipe->compatible_machine_ids.end();
                effectiveMachKey = machValid
                    ? resolvedMachKey
                    : resolveTargetPreferredMachine(targetRecipe->compatible_machine_ids, resolvedPrefMachines);
            }

            const gamedata::Machine* machine = tgtGd.findMachine(effectiveMachKey);
            const gamedata::Profile* profile =
                machine ? tgtGd.findProfile(machine->profile) : tgtGd.findProfile("default");

            // Evaluate node in target pack to learn any dynamic res_expr resources
            auto nodeParams = gamedata::resolveInitialNodeParams(
                tgtGd, effectiveMachKey, resolvedRecipeKey, &targetResolvedGlobals);
            if (nodeJson.contains("params") && nodeJson["params"].is_object() && profile) {
                for (auto pit = nodeJson["params"].begin(); pit != nodeJson["params"].end(); ++pit) {
                    const gamedata::ParameterDef* pdef = tgtGd.findParameter(pit.key());
                    if (!pdef) continue;
                    if (std::find(profile->params.begin(), profile->params.end(), pit.key()) == profile->params.end()) {
                        continue;
                    }
                    if (pdef->type == gamedata::ParameterType::Number ||
                        pdef->type == gamedata::ParameterType::Int) {
                        if (pit.value().is_string()) {
                            const auto res = expr::evalUserMathExpr(expr::trimMathExpr(pit.value().get<std::string>()));
                            if (res.ok) nodeParams[pit.key()] = gamedata::ParamValue::number(res.value);
                        } else if (pit.value().is_number() && std::isfinite(pit.value().get<double>())) {
                            nodeParams[pit.key()] = gamedata::ParamValue::number(pit.value().get<double>());
                        }
                    } else if (auto pv = gamedata::ParamValue::fromJson(pit.value())) {
                        nodeParams[pit.key()] = std::move(*pv);
                    }
                }
            }

            const gamedata::NodeEval targetEval = gamedata::evaluateNode(
                tgtGd, effectiveMachKey, resolvedRecipeKey, nodeParams, targetResolvedGlobals, base.name);
            std::unordered_map<std::string, std::string> evalSlotRes;
            for (const auto& ep : targetEval.ports) {
                if (!ep.slot_key.empty() && !ep.resource.empty()) {
                    evalSlotRes[ep.slot_key] = ep.resource;
                }
            }

            struct TargetSlot {
                std::string slot_key;
                std::string resource_key;
                bool is_input = true;
            };
            auto resolveTargetSlotRes = [&](const std::string& sk, const std::optional<std::string>& staticRes) {
                if (auto it = evalSlotRes.find(sk); it != evalSlotRes.end()) {
                    return it->second;
                }
                return staticRes.value_or("");
            };

            std::vector<TargetSlot> expectedSlots;
            std::unordered_map<std::string, size_t> expectedIndexBySlot;
            auto addExpected = [&](const std::string& sk, const std::optional<std::string>& staticRes, bool isInput) {
                expectedIndexBySlot[sk] = expectedSlots.size();
                expectedSlots.push_back({sk, resolveTargetSlotRes(sk, staticRes), isInput});
            };
            for (size_t i = 0; i < targetRecipe->in.size(); ++i) {
                std::string sk = targetRecipe->in[i].slot_key.empty()
                    ? ("in:" + std::to_string(i)) : targetRecipe->in[i].slot_key;
                addExpected(sk, targetRecipe->in[i].res, true);
            }
            if (profile) {
                for (const auto& ep : profile->extra_ports) {
                    if (ep.dir == "in") {
                        std::string sk = ep.slot_key.empty() ? ("xin:" + ep.id) : ep.slot_key;
                        addExpected(sk, ep.resource, true);
                    }
                }
            }
            for (size_t i = 0; i < targetRecipe->out.size(); ++i) {
                std::string sk = targetRecipe->out[i].slot_key.empty()
                    ? ("out:" + std::to_string(i)) : targetRecipe->out[i].slot_key;
                addExpected(sk, targetRecipe->out[i].res, false);
            }
            if (profile) {
                for (const auto& ep : profile->extra_ports) {
                    if (ep.dir == "out") {
                        std::string sk = ep.slot_key.empty() ? ("xout:" + ep.id) : ep.slot_key;
                        addExpected(sk, ep.resource, false);
                    }
                }
            }

            struct StoredEntry {
                std::string old_slot;
                uint64_t port_id = 0;
                std::string resolved_old_res;
                bool is_input = true;
                bool anchored = false;
                std::string final_slot;
            };
            std::vector<StoredEntry> storedEntries;
            const auto& portsObj = nodeJson["ports"];
            storedEntries.reserve(portsObj.size());
            for (auto it = portsObj.begin(); it != portsObj.end(); ++it) {
                if (!it.value().is_number()) continue;
                StoredEntry entry;
                entry.old_slot = it.key();
                entry.port_id = it.value().get<uint64_t>();
                entry.is_input = isInputSlotKey(entry.old_slot);
                entry.final_slot = entry.old_slot;

                if (auto pIt = base.ports_by_slot.find(entry.old_slot); pIt != base.ports_by_slot.end()) {
                    entry.is_input = pIt->second.is_input;
                    if (!pIt->second.raw_resource.empty()) {
                        const std::string resolved = tgtGd.resolveResourceId(pIt->second.raw_resource);
                        entry.resolved_old_res = resolved.empty() ? pIt->second.raw_resource : resolved;
                    }
                }
                storedEntries.push_back(std::move(entry));
            }
            // Deterministic order for reproducible remapping reports
            std::sort(storedEntries.begin(), storedEntries.end(),
                      [](const StoredEntry& a, const StoredEntry& b) {
                          return a.old_slot < b.old_slot;
                      });

            std::vector<bool> targetClaimed(expectedSlots.size(), false);

            // Pass A: Anchor stored slots whose slot_key still exists with matching resource (or empty/dynamic)
            for (auto& se : storedEntries) {
                auto expIt = expectedIndexBySlot.find(se.old_slot);
                if (expIt == expectedIndexBySlot.end()) continue;
                const TargetSlot& ts = expectedSlots[expIt->second];
                if (ts.is_input != se.is_input) continue;
                if (se.resolved_old_res.empty() || ts.resource_key.empty() ||
                    se.resolved_old_res == ts.resource_key) {
                    se.anchored = true;
                    targetClaimed[expIt->second] = true;
                }
            }

            // Count unanchored candidates per (is_input, resource_key) to ensure uniqueness
            auto makeKey = [](bool isInput, const std::string& res) {
                return (isInput ? std::string("I:") : std::string("O:")) + res;
            };
            std::unordered_map<std::string, size_t> candidateCountByDirRes;
            for (const auto& se : storedEntries) {
                if (se.anchored || se.resolved_old_res.empty()) continue;
                ++candidateCountByDirRes[makeKey(se.is_input, se.resolved_old_res)];
            }

            // Pass B: Unique 1-to-1 rescue for unanchored stored slots
            bool anyRemapped = false;
            std::unordered_set<std::string> claimedSlotKeys;
            for (const auto& se : storedEntries) {
                if (se.anchored) claimedSlotKeys.insert(se.old_slot);
            }

            for (auto& se : storedEntries) {
                if (se.anchored || se.resolved_old_res.empty()) continue;
                if (candidateCountByDirRes[makeKey(se.is_input, se.resolved_old_res)] != 1) {
                    continue; // Multiple candidates share this resource in this direction; don't guess
                }

                std::optional<size_t> uniqueTargetIdx;
                bool ambiguousTarget = false;
                for (size_t ti = 0; ti < expectedSlots.size(); ++ti) {
                    if (targetClaimed[ti]) continue;
                    const TargetSlot& ts = expectedSlots[ti];
                    if (ts.is_input != se.is_input) continue;
                    if (ts.resource_key == se.resolved_old_res) {
                        if (uniqueTargetIdx.has_value()) {
                            ambiguousTarget = true;
                            break;
                        }
                        uniqueTargetIdx = ti;
                    }
                }

                if (uniqueTargetIdx.has_value() && !ambiguousTarget) {
                    const std::string& newSlot = expectedSlots[*uniqueTargetIdx].slot_key;
                    targetClaimed[*uniqueTargetIdx] = true;
                    se.final_slot = newSlot;
                    claimedSlotKeys.insert(newSlot);
                    anyRemapped = true;

                    RemappedPortInfo info;
                    info.node = MigrationNodeRef{base.id, base.subgraph_id, base.name, base.subgraph_path};
                    info.port_id = se.port_id;
                    info.old_slot_key = se.old_slot;
                    info.new_slot_key = newSlot;
                    info.resource_key = se.resolved_old_res;
                    report.remapped_ports.push_back(std::move(info));
                }
            }

            // Pass C: Rebuild nodeJson["ports"] without collisions
            if (anyRemapped) {
                nlohmann::json rebuiltPorts = nlohmann::json::object();
                std::unordered_set<std::string> usedFinalSlots;
                // First place anchored and successfully remapped ports
                for (const auto& se : storedEntries) {
                    if (se.anchored || se.final_slot != se.old_slot) {
                        rebuiltPorts[se.final_slot] = se.port_id;
                        usedFinalSlots.insert(se.final_slot);
                    }
                }
                // Then place remaining unrescued ports; if their old_slot was legitimately claimed
                // by a rescued port, preserve them under a unique directional legacy key so
                // deserializeNode keeps them as inactive unresolved ports instead of clobbering.
                int legacyIdx = 0;
                for (const auto& se : storedEntries) {
                    if (se.anchored || se.final_slot != se.old_slot) continue;
                    std::string slotToWrite = se.old_slot;
                    if (usedFinalSlots.count(slotToWrite) > 0) {
                        const std::string prefix = se.is_input ? "in:removed_" : "out:removed_";
                        do {
                            slotToWrite = prefix + std::to_string(legacyIdx++);
                        } while (usedFinalSlots.count(slotToWrite) > 0 ||
                                 expectedIndexBySlot.count(slotToWrite) > 0);
                    }
                    rebuiltPorts[slotToWrite] = se.port_id;
                    usedFinalSlots.insert(slotToWrite);
                }
                nodeJson["ports"] = std::move(rebuiltPorts);
            }
        }
    }

    // 5. Deserialize into a fresh FactoryGraph bound to targetGameData
    auto migrated = std::make_unique<FactoryGraph>(targetGameData);
    if (!migrated->deserialize(graphJson, targetGameData)) {
        result.error = migrated->getLastLoadError().empty()
            ? "Failed to deserialize project against target game data."
            : migrated->getLastLoadError();
        return result;
    }

    // 6. Populate detailed MigrationReport
    report.total_nodes = migrated->getNodes().size();
    report.warnings = migrated->getLoadWarnings();
    if (migrated->getUnresolvedGlobals().is_object()) {
        report.unknown_globals_preserved = migrated->getUnresolvedGlobals().size();
    }

    std::vector<const Node*> sortedMigratedNodes;
    sortedMigratedNodes.reserve(migrated->getNodes().size());
    for (const Node& n : migrated->getNodes()) {
        sortedMigratedNodes.push_back(&n);
    }
    std::sort(sortedMigratedNodes.begin(), sortedMigratedNodes.end(),
              [](const Node* a, const Node* b) { return a->id < b->id; });

    for (const Node* n : sortedMigratedNodes) {
        const auto baseIt = sourceBaselines.find(n->id);
        const bool hadBase = (baseIt != sourceBaselines.end());
        const bool wasUnresolved = hadBase ? baseIt->second.was_unresolved : false;
        const MigrationNodeRef nodeRef{
            n->id,
            n->subgraph_id,
            n->name,
            formatNodeSubgraphPath(*migrated, n->subgraph_id)
        };

        if (n->unresolved_params.is_object()) {
            report.unknown_params_preserved += n->unresolved_params.size();
        }

        if (n->is_unresolved) {
            if (wasUnresolved) {
                ++report.still_unresolved_nodes;
            } else {
                ++report.newly_unresolved_nodes;
            }
            UnresolvedNodeInfo uinfo;
            uinfo.node = nodeRef;
            uinfo.kind = n->kind;
            uinfo.recipe_key = n->selected_recipe_key;
            uinfo.machine_key = n->machine_key;
            uinfo.resource_key = n->virtual_resource_key;
            uinfo.was_already_unresolved = wasUnresolved;
            report.unresolved_nodes.push_back(std::move(uinfo));
            continue;
        }

        if (wasUnresolved) {
            ++report.newly_resolved_nodes;
        } else if (hadBase) {
            const SourceNodeBaseline& base = baseIt->second;
            bool usedAlias = false;
            if (n->isVirtualTerminal()) {
                usedAlias = (!base.raw_virtual_res_key.empty() &&
                             n->virtual_resource_key != base.raw_virtual_res_key);
            } else {
                const bool recipeAliased = (!base.raw_recipe_key.empty() &&
                                            n->selected_recipe_key != base.raw_recipe_key);
                const std::string resolvedOldMach = base.raw_machine_key.empty()
                    ? std::string{} : tgtGd.resolveMachineId(base.raw_machine_key);
                const bool machineAliased = (!base.raw_machine_key.empty() &&
                                             !resolvedOldMach.empty() &&
                                             resolvedOldMach != base.raw_machine_key &&
                                             n->machine_key == resolvedOldMach);
                usedAlias = recipeAliased || machineAliased;

                // Machine fallback: old machine resolved in target pack, yet node switched to another machine
                // because old machine is no longer compatible with the recipe.
                const std::string expectedMach = resolvedOldMach.empty() ? base.raw_machine_key : resolvedOldMach;
                if (!expectedMach.empty() && n->machine_key != expectedMach) {
                    report.machine_fallbacks.push_back(MachineFallbackInfo{
                        nodeRef, expectedMach, n->machine_key
                    });
                }
            }

            if (usedAlias) {
                ++report.resolved_via_alias;
            } else {
                ++report.resolved_unchanged;
            }
        } else {
            ++report.resolved_unchanged;
        }

        // Count removed (now-unresolved) and newly added port slots on resolved nodes
        size_t resolvedPortCount = 0;
        size_t unresolvedPortCount = 0;
        auto inspectPorts = [&](const std::vector<uint64_t>& pids) {
            for (uint64_t pid : pids) {
                if (const Port* p = migrated->getPort(pid)) {
                    if (p->is_unresolved) {
                        ++unresolvedPortCount;
                    } else {
                        ++resolvedPortCount;
                    }
                }
            }
        };
        inspectPorts(n->input_ports);
        inspectPorts(n->output_ports);
        report.removed_port_slots += unresolvedPortCount;
        if (hadBase) {
            const size_t prevValidSlots = baseIt->second.stored_slot_count;
            if (resolvedPortCount > prevValidSlots) {
                report.added_port_slots += (resolvedPortCount - prevValidSlots);
            }
        }
    }

    // Broken / inactive wires after migration
    std::vector<const Connection*> sortedConns;
    sortedConns.reserve(migrated->getConnections().size());
    for (const Connection& c : migrated->getConnections()) {
        sortedConns.push_back(&c);
    }
    std::sort(sortedConns.begin(), sortedConns.end(),
              [](const Connection* a, const Connection* b) { return a->id < b->id; });

    for (const Connection* c : sortedConns) {
        if (c->state == WireState::OK) continue;
        WireImpactInfo winfo;
        winfo.connection_id = c->id;
        winfo.state = c->state;
        if (const Port* fp = migrated->getPort(c->from_port)) {
            winfo.from_node_id = fp->node_id;
            winfo.from_resource = fp->resource_key;
            if (const Node* fn = migrated->getNode(fp->node_id)) {
                winfo.from_node_name = fn->name;
            }
        }
        if (const Port* tp = migrated->getPort(c->to_port)) {
            winfo.to_node_id = tp->node_id;
            winfo.to_resource = tp->resource_key;
            if (const Node* tn = migrated->getNode(tp->node_id)) {
                winfo.to_node_name = tn->name;
            }
        }
        report.broken_wires.push_back(std::move(winfo));
    }

    // Collect full static diagnostics (unsolved solver so only non-bottleneck issues are collected)
    FactorySolver emptySolver;
    report.problems = collectProblems(*migrated, emptySolver);

    result.migrated_graph = std::move(migrated);
    result.ok = true;
    LOG(INFO) << "ProjectMigrator: dry-run " << report.source_game_id << " (" << report.source_data_version
              << ") -> " << report.target_game_id << " (" << report.target_data_version
              << "): nodes=" << report.total_nodes
              << ", newly_unresolved=" << report.newly_unresolved_nodes
              << ", remapped_ports=" << report.remapped_ports.size()
              << ", broken_wires=" << report.broken_wires.size();
    return result;
}
