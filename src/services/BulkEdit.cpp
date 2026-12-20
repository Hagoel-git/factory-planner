#include "services/BulkEdit.h"

#include "core/graph/FactoryGraph.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace {

const gamedata::Profile* resolveNodeProfile(const GameData& gameData, const Node& node) {
    const Machine* mach = gameData.findMachine(node.machine_key);
    const std::string profId = mach ? mach->profile : "default";
    return gameData.findProfile(profId);
}

gamedata::EvaluatedParamUi resolveNodeParamUi(
    const GameData& gameData,
    const gamedata::NodeEval* eval,
    const gamedata::ParameterDef& pdef) {
    if (eval) {
        if (auto it = eval->param_ui.find(pdef.id); it != eval->param_ui.end()) {
            return it->second;
        }
    }
    gamedata::EvaluatedParamUi fallback;
    fallback.visible = true;
    if (pdef.min.is_present && pdef.min.is_literal) {
        fallback.has_min = true;
        fallback.min_val = pdef.min.literal_value;
    }
    if (pdef.max.is_present && pdef.max.is_literal) {
        fallback.has_max = true;
        fallback.max_val = pdef.max.literal_value;
    }
    if (pdef.count.is_present && pdef.count.is_literal) {
        fallback.slot_count = static_cast<int>(std::llround(pdef.count.literal_value));
    }
    if (pdef.type == gamedata::ParameterType::Enum || pdef.type == gamedata::ParameterType::Slots) {
        if (const auto* os = gameData.findOptionSet(pdef.option_set)) {
            fallback.allowed_options.reserve(os->options.size());
            for (const auto& opt : os->options) {
                fallback.allowed_options.push_back(opt.key);
            }
        }
    } else if (pdef.type == gamedata::ParameterType::ResourceChoice) {
        fallback.allowed_resources = pdef.resources;
    }
    return fallback;
}

gamedata::ParamValue resolveEffectiveParamVal(
    const Node& node,
    const gamedata::NodeEval* eval,
    const gamedata::ParameterDef& pdef) {
    if (eval) {
        if (auto it = eval->resolved_params.find(pdef.id); it != eval->resolved_params.end()) {
            return it->second;
        }
    }
    if (auto it = node.params.find(pdef.id); it != node.params.end()) {
        return it->second;
    }
    return pdef.default_value;
}

bool paramValuesEqual(const gamedata::ParamValue& a, const gamedata::ParamValue& b) {
    if (a.data.index() != b.data.index()) {
        return false;
    }
    if (a.isNumber()) {
        return std::abs(a.asNumber() - b.asNumber()) <= 1e-9;
    }
    if (a.isBool()) {
        return a.asBool() == b.asBool();
    }
    if (a.isString()) {
        return a.asString() == b.asString();
    }
    if (a.isSlots()) {
        return a.asSlots() == b.asSlots();
    }
    return true;
}

std::vector<std::string> intersectOrderedStrings(
    const std::vector<std::string>& current,
    const std::vector<std::string>& next) {
    std::unordered_set<std::string> nextSet(next.begin(), next.end());
    std::vector<std::string> out;
    out.reserve(std::min(current.size(), next.size()));
    for (const std::string& item : current) {
        if (nextSet.contains(item)) {
            out.push_back(item);
        }
    }
    return out;
}

bool profileContainsParam(const gamedata::Profile* prof, const std::string& paramId) {
    if (!prof) return false;
    return std::find(prof->params.begin(), prof->params.end(), paramId) != prof->params.end();
}

} // namespace

SharedInspectorData computeSharedInspectorData(
    const FactoryGraph& graph,
    const std::vector<uint64_t>& nodeIds) {
    SharedInspectorData data;
    const GameData& gameData = graph.getGameData();

    std::vector<const Node*> nodes;
    nodes.reserve(nodeIds.size());
    std::unordered_set<uint64_t> seenIds;
    for (uint64_t nid : nodeIds) {
        if (!seenIds.insert(nid).second) continue;
        const Node* n = graph.getNode(nid);
        if (!n) continue;
        data.valid_node_ids.push_back(nid);
        nodes.push_back(n);
    }

    if (nodes.empty()) {
        return data;
    }

    data.all_muted = true;
    for (const Node* n : nodes) {
        if (graph.isNodeEffectivelyMuted(n->id)) {
            // keep all_muted true
        } else {
            data.any_unmuted = true;
            data.all_muted = false;
        }
    }

    // If any selected node is unresolved or a virtual terminal, we cannot safely compute shared recipes/machines/params.
    for (const Node* n : nodes) {
        if (n->is_unresolved || n->isVirtualTerminal()) {
            return data;
        }
    }

    // 1. Common visible compatible machines (intersection preserving first node's compatible list order).
    bool initializedMachines = false;
    data.machine_is_uniform = true;
    data.uniform_machine_key = nodes.front()->machine_key;

    for (const Node* n : nodes) {
        if (n->machine_key != data.uniform_machine_key) {
            data.machine_is_uniform = false;
        }
        const Recipe* rec = gameData.findRecipe(n->selected_recipe_key);
        if (!rec) {
            data.common_machines.clear();
            initializedMachines = true;
            break;
        }
        std::vector<std::string> visibleForNode;
        visibleForNode.reserve(rec->compatible_machine_ids.size());
        for (const std::string& mKey : rec->compatible_machine_ids) {
            if (graph.isMachineVisibleForRecipe(mKey, n->selected_recipe_key)) {
                visibleForNode.push_back(mKey);
            }
        }
        if (!initializedMachines) {
            data.common_machines = std::move(visibleForNode);
            initializedMachines = true;
        } else {
            data.common_machines = intersectOrderedStrings(data.common_machines, visibleForNode);
        }
    }
    if (!data.machine_is_uniform) {
        data.uniform_machine_key.clear();
    }

    // 2. Shared visible profile parameters (intersection preserving first node's profile param order).
    const gamedata::Profile* firstProfile = resolveNodeProfile(gameData, *nodes.front());
    if (!firstProfile) {
        return data;
    }

    std::vector<std::string> commonParamIds;
    {
        const gamedata::NodeEval* firstEval = graph.getNodeEval(nodes.front()->id);
        for (const std::string& pid : firstProfile->params) {
            const gamedata::ParameterDef* pdef = gameData.findParameter(pid);
            if (!pdef) continue;
            const gamedata::EvaluatedParamUi ui = resolveNodeParamUi(gameData, firstEval, *pdef);
            if (!ui.visible) continue;
            commonParamIds.push_back(pid);
        }
    }

    for (size_t i = 1; i < nodes.size() && !commonParamIds.empty(); ++i) {
        const Node* n = nodes[i];
        const gamedata::Profile* prof = resolveNodeProfile(gameData, *n);
        if (!prof) {
            commonParamIds.clear();
            break;
        }
        const gamedata::NodeEval* eval = graph.getNodeEval(n->id);
        std::vector<std::string> visibleThisNode;
        for (const std::string& pid : prof->params) {
            const gamedata::ParameterDef* pdef = gameData.findParameter(pid);
            if (!pdef) continue;
            if (resolveNodeParamUi(gameData, eval, *pdef).visible) {
                visibleThisNode.push_back(pid);
            }
        }
        commonParamIds = intersectOrderedStrings(commonParamIds, visibleThisNode);
    }

    data.shared_params.reserve(commonParamIds.size());
    for (const std::string& pid : commonParamIds) {
        const gamedata::ParameterDef* pdef = gameData.findParameter(pid);
        if (!pdef) continue;

        SharedParamInfo info;
        info.def = pdef;
        info.is_uniform = true;
        info.all_have_formula = true;
        info.has_uniform_formula = true;

        bool first = true;
        for (const Node* n : nodes) {
            const gamedata::NodeEval* eval = graph.getNodeEval(n->id);
            const gamedata::EvaluatedParamUi ui = resolveNodeParamUi(gameData, eval, *pdef);
            const gamedata::ParamValue val = resolveEffectiveParamVal(*n, eval, *pdef);

            const auto exprIt = n->param_exprs.find(pid);
            const bool hasExpr = (exprIt != n->param_exprs.end() && !exprIt->second.empty());
            if (!hasExpr) {
                info.all_have_formula = false;
            }

            if (first) {
                info.uniform_value = val;
                if (hasExpr) {
                    info.uniform_formula = exprIt->second;
                } else {
                    info.has_uniform_formula = false;
                }
                info.has_min = ui.has_min;
                info.min_val = ui.min_val;
                info.has_max = ui.has_max;
                info.max_val = ui.max_val;
                info.allowed_options = ui.allowed_options;
                info.allowed_resources = ui.allowed_resources;
                info.common_slot_count = (pdef->type == gamedata::ParameterType::Slots && ui.slot_count > 0)
                    ? ui.slot_count
                    : -1;
                if (info.common_slot_count > 0) {
                    const size_t sc = static_cast<size_t>(info.common_slot_count);
                    info.slot_is_uniform.assign(sc, true);
                    info.slot_uniform_values.assign(sc, std::nullopt);
                    if (val.isSlots()) {
                        const auto& slots = val.asSlots();
                        for (size_t s = 0; s < sc && s < slots.size(); ++s) {
                            info.slot_uniform_values[s] = slots[s];
                        }
                    }
                }
                first = false;
            } else {
                if (!paramValuesEqual(info.uniform_value, val)) {
                    info.is_uniform = false;
                }
                if (!hasExpr || !info.has_uniform_formula || exprIt->second != info.uniform_formula) {
                    info.has_uniform_formula = false;
                }
                if (ui.has_min) {
                    if (!info.has_min || ui.min_val > info.min_val) {
                        info.has_min = true;
                        info.min_val = ui.min_val;
                    }
                }
                if (ui.has_max) {
                    if (!info.has_max || ui.max_val < info.max_val) {
                        info.has_max = true;
                        info.max_val = ui.max_val;
                    }
                }
                if (pdef->type == gamedata::ParameterType::Enum ||
                    pdef->type == gamedata::ParameterType::Slots) {
                    info.allowed_options = intersectOrderedStrings(info.allowed_options, ui.allowed_options);
                } else if (pdef->type == gamedata::ParameterType::ResourceChoice) {
                    info.allowed_resources = intersectOrderedStrings(info.allowed_resources, ui.allowed_resources);
                }
                if (info.common_slot_count > 0) {
                    if (ui.slot_count != info.common_slot_count) {
                        info.common_slot_count = -1;
                        info.slot_is_uniform.clear();
                        info.slot_uniform_values.clear();
                    } else {
                        const size_t sc = static_cast<size_t>(info.common_slot_count);
                        for (size_t s = 0; s < sc; ++s) {
                            std::optional<std::string> slotVal;
                            if (val.isSlots() && s < val.asSlots().size()) {
                                slotVal = val.asSlots()[s];
                            }
                            if (slotVal != info.slot_uniform_values[s]) {
                                info.slot_is_uniform[s] = false;
                            }
                        }
                    }
                }
            }
        }

        if (info.has_min && info.has_max && info.min_val > info.max_val) {
            // Incompatible dynamic bounds across selected nodes: relax so MathInput still works cleanly.
            info.has_min = false;
            info.has_max = false;
        }
        if (!info.has_uniform_formula) {
            info.uniform_formula.clear();
        }
        data.shared_params.push_back(std::move(info));
    }

    return data;
}

std::unique_ptr<CompositeCommand> buildBulkChangeMachineCommand(
    const FactoryGraph& graph,
    const std::vector<uint64_t>& nodeIds,
    const std::string& newMachineKey) {
    if (newMachineKey.empty()) {
        return nullptr;
    }
    const GameData& gameData = graph.getGameData();
    std::vector<std::unique_ptr<Command>> sub;
    std::unordered_set<uint64_t> seen;

    for (uint64_t nid : nodeIds) {
        if (!seen.insert(nid).second) continue;
        const Node* n = graph.getNode(nid);
        if (!n || n->is_unresolved || n->isVirtualTerminal()) continue;
        if (n->machine_key == newMachineKey) continue;
        if (!gameData.canMachineRunRecipe(newMachineKey, n->selected_recipe_key)) continue;
        if (!graph.isMachineVisibleForRecipe(newMachineKey, n->selected_recipe_key)) continue;
        sub.push_back(std::make_unique<ChangeMachineCommand>(nid, n->machine_key, newMachineKey));
    }
    if (sub.empty()) {
        return nullptr;
    }

    auto cmd = std::make_unique<CompositeCommand>(
        "Bulk Change Machine (" + std::to_string(sub.size()) + " nodes)",
        CommandFlags{true, true});
    for (auto& c : sub) {
        cmd->addCommand(std::move(c));
    }
    return cmd;
}

std::unique_ptr<CompositeCommand> buildBulkChangeParamCommand(
    const FactoryGraph& graph,
    const std::vector<uint64_t>& nodeIds,
    const std::string& paramId,
    const gamedata::ParamValue& newValue) {
    const GameData& gameData = graph.getGameData();
    const gamedata::ParameterDef* pdef = gameData.findParameter(paramId);
    if (!pdef) {
        return nullptr;
    }

    std::vector<std::unique_ptr<Command>> sub;
    std::unordered_set<uint64_t> seen;

    for (uint64_t nid : nodeIds) {
        if (!seen.insert(nid).second) continue;
        const Node* n = graph.getNode(nid);
        if (!n || n->is_unresolved || n->isVirtualTerminal()) continue;
        if (!profileContainsParam(resolveNodeProfile(gameData, *n), paramId)) continue;

        const gamedata::NodeEval* eval = graph.getNodeEval(nid);
        const gamedata::ParamValue effective = resolveEffectiveParamVal(*n, eval, *pdef);
        if (paramValuesEqual(effective, newValue) && n->params.contains(paramId)) {
            continue;
        }
        std::optional<gamedata::ParamValue> oldStored;
        if (auto it = n->params.find(paramId); it != n->params.end()) {
            oldStored = it->second;
        }
        sub.push_back(std::make_unique<ChangeNodeParamCommand>(nid, paramId, std::move(oldStored), newValue));
    }
    if (sub.empty()) {
        return nullptr;
    }

    auto cmd = std::make_unique<CompositeCommand>(
        "Bulk Edit '" + paramId + "' (" + std::to_string(sub.size()) + " nodes)",
        CommandFlags{true, false});
    for (auto& c : sub) {
        cmd->addCommand(std::move(c));
    }
    return cmd;
}

std::unique_ptr<CompositeCommand> buildBulkChangeParamFormulaCommand(
    const FactoryGraph& graph,
    const std::vector<uint64_t>& nodeIds,
    const std::string& paramId,
    const std::optional<std::string>& newFormula) {
    const GameData& gameData = graph.getGameData();
    const gamedata::ParameterDef* pdef = gameData.findParameter(paramId);
    if (!pdef) {
        return nullptr;
    }

    std::vector<std::unique_ptr<Command>> sub;
    std::unordered_set<uint64_t> seen;

    for (uint64_t nid : nodeIds) {
        if (!seen.insert(nid).second) continue;
        const Node* n = graph.getNode(nid);
        if (!n || n->is_unresolved || n->isVirtualTerminal()) continue;
        if (!profileContainsParam(resolveNodeProfile(gameData, *n), paramId)) continue;

        std::optional<std::string> oldFormula;
        if (auto it = n->param_exprs.find(paramId); it != n->param_exprs.end()) {
            oldFormula = it->second;
        }
        if (oldFormula == newFormula) {
            continue;
        }
        sub.push_back(ChangeNodeParamCommand::forFormula(nid, paramId, std::move(oldFormula), newFormula));
    }
    if (sub.empty()) {
        return nullptr;
    }

    auto cmd = std::make_unique<CompositeCommand>(
        "Bulk Edit '" + paramId + "' (" + std::to_string(sub.size()) + " nodes)",
        CommandFlags{true, false});
    for (auto& c : sub) {
        cmd->addCommand(std::move(c));
    }
    return cmd;
}

std::unique_ptr<CompositeCommand> buildBulkChangeSlotCommand(
    const FactoryGraph& graph,
    const std::vector<uint64_t>& nodeIds,
    const std::string& paramId,
    size_t slotIndex,
    const std::optional<std::string>& optionKey) {
    const GameData& gameData = graph.getGameData();
    const gamedata::ParameterDef* pdef = gameData.findParameter(paramId);
    if (!pdef || pdef->type != gamedata::ParameterType::Slots) {
        return nullptr;
    }

    std::vector<std::unique_ptr<Command>> sub;
    std::unordered_set<uint64_t> seen;

    for (uint64_t nid : nodeIds) {
        if (!seen.insert(nid).second) continue;
        const Node* n = graph.getNode(nid);
        if (!n || n->is_unresolved || n->isVirtualTerminal()) continue;
        if (!profileContainsParam(resolveNodeProfile(gameData, *n), paramId)) continue;

        const gamedata::NodeEval* eval = graph.getNodeEval(nid);
        const gamedata::EvaluatedParamUi ui = resolveNodeParamUi(gameData, eval, *pdef);
        if (ui.slot_count <= 0 || slotIndex >= static_cast<size_t>(ui.slot_count)) {
            continue;
        }

        const gamedata::ParamValue currentVal = resolveEffectiveParamVal(*n, eval, *pdef);
        std::vector<std::optional<std::string>> slots;
        if (currentVal.isSlots()) {
            slots = currentVal.asSlots();
        }
        slots.resize(static_cast<size_t>(ui.slot_count), std::nullopt);
        if (slots[slotIndex] == optionKey) {
            continue;
        }
        slots[slotIndex] = optionKey;

        std::optional<gamedata::ParamValue> oldStored;
        if (auto it = n->params.find(paramId); it != n->params.end()) {
            oldStored = it->second;
        }
        sub.push_back(std::make_unique<ChangeNodeParamCommand>(
            nid, paramId, std::move(oldStored), gamedata::ParamValue::slots(std::move(slots))));
    }
    if (sub.empty()) {
        return nullptr;
    }

    auto cmd = std::make_unique<CompositeCommand>(
        "Bulk Edit Slot '" + paramId + "' (" + std::to_string(sub.size()) + " nodes)",
        CommandFlags{true, false});
    for (auto& c : sub) {
        cmd->addCommand(std::move(c));
    }
    return cmd;
}
