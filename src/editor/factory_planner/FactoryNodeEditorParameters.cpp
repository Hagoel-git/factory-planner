#define IMGUI_DEFINE_MATH_OPERATORS
#include "FactoryNodeEditor.h"
#include "FactoryNodeEditorInternal.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_node_editor.h"
#include "imgui_node_editor_internal.h"

#include <unordered_map>
#include <string>
#include <utility>
#include <cinttypes>
#include <cmath>
#include <cfloat>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <functional>
#include <limits>
#include <unordered_set>

#include "common/IdUtils.h"
#include "common/CopyBuffer.h"
#include "common/FilesystemUtils.h"
#include "common/NumberFormat.h"
#include "common/StringUtils.h"
#include "core/graph/NodeLayout.h"
#include "editor/Theme.h"
#include "editor/widgets/VectorIcons.h"
#include "services/FontRegistry.h"
#include "services/IconCache.h"
#include "services/NotificationManager.h"
#include "services/ProjectIo.h"
#include "services/SettingsManager.h"

namespace ed = ax::NodeEditor;
using namespace factory_editor_internal;

gamedata::EvaluatedParamUi FactoryNodeEditor::resolveEffectiveParamUi(
    const GameData& gameData,
    const gamedata::NodeEval* eval,
    const gamedata::ParameterDef& pdef) {
    if (eval) {
        if (auto it = eval->param_ui.find(pdef.id); it != eval->param_ui.end()) {
            return it->second;
        }
    }
    gamedata::EvaluatedParamUi fallback;
    bool hasEvalVisible = false;
    if (eval) {
        if (auto vit = eval->param_visible.find(pdef.id); vit != eval->param_visible.end()) {
            fallback.visible = vit->second;
            hasEvalVisible = true;
        }
    }
    if (!hasEvalVisible && pdef.visible_if.is_present && pdef.visible_if.is_literal) {
        fallback.visible = pdef.visible_if.literal_value;
    }
    if (pdef.min.is_present && pdef.min.is_literal) {
        fallback.has_min = true;
        fallback.min_val = pdef.min.literal_value;
    }
    if (pdef.max.is_present && pdef.max.is_literal) {
        fallback.has_max = true;
        fallback.max_val = pdef.max.literal_value;
    }
    if (pdef.type == gamedata::ParameterType::Int) {
        if (fallback.has_min) fallback.min_val = std::ceil(fallback.min_val - 1e-9);
        if (fallback.has_max) fallback.max_val = std::floor(fallback.max_val + 1e-9);
    }
    if (fallback.has_min && fallback.has_max && fallback.min_val > fallback.max_val) {
        fallback.has_min = false;
        fallback.has_max = false;
        fallback.min_val = 0.0;
        fallback.max_val = 0.0;
    }
    if (pdef.type == gamedata::ParameterType::Slots && pdef.count.is_literal) {
        int64_t c = std::llround(pdef.count.literal_value);
        fallback.slot_count = static_cast<size_t>(std::clamp<int64_t>(c, 0, 64));
    }
    const bool allowAllByLiteral = !pdef.allowed_if.is_present ||
        (pdef.allowed_if.is_literal && pdef.allowed_if.literal_value);
    if (allowAllByLiteral) {
        if (pdef.type == gamedata::ParameterType::Enum || pdef.type == gamedata::ParameterType::Slots) {
            if (const auto* os = gameData.findOptionSet(pdef.option_set)) {
                for (const auto& opt : os->options) {
                    fallback.allowed_options.push_back(opt.key);
                }
            }
        } else if (pdef.type == gamedata::ParameterType::ResourceChoice) {
            fallback.allowed_resources = pdef.candidate_resources;
        }
    }
    return fallback;
}

gamedata::EvaluatedParamUi FactoryNodeEditor::resolveEffectiveGlobalUi(
    const GameData& gameData,
    const gamedata::ResolvedGlobals& resolvedGlobals,
    const gamedata::ParameterDef& gdef) {
    if (auto it = resolvedGlobals.param_ui.find(gdef.id); it != resolvedGlobals.param_ui.end()) {
        return it->second;
    }
    gamedata::EvaluatedParamUi fallback = resolveEffectiveParamUi(gameData, nullptr, gdef);
    if (auto vit = resolvedGlobals.visible.find(gdef.id); vit != resolvedGlobals.visible.end()) {
        fallback.visible = vit->second;
    }
    return fallback;
}


bool FactoryNodeEditor::hasPendingParamEdit() const {
    if (!m_activeParamEdit.active || !m_activeParamEdit.dirty) {
        return false;
    }
    if (m_activeParamEdit.isFormulaMode) {
        return m_activeParamEdit.originalFormula != m_activeParamEdit.currentFormula;
    }
    return !m_activeParamEdit.originalStoredValue.has_value() ||
           *m_activeParamEdit.originalStoredValue != m_activeParamEdit.currentValue;
}

bool FactoryNodeEditor::hasPendingPinConstraintEdit() const {
    if (!m_isContextMenuInitialized || !m_contextPinEdited || !m_contextPinCurrentValid) {
        return false;
    }
    if (m_contextPinCurrentExpr == m_contextPinInitialEditExpr) {
        return false;
    }
    const gamedata::RateUnit activeUnit = m_graph->getRateUnit();
    return (m_contextPinCurrentExpr != m_contextPinOriginalExpr) ||
           (!m_contextPinCurrentExpr.empty() && activeUnit != m_contextPinOriginalUnit);
}

bool FactoryNodeEditor::hasPendingMachineConstraintEdit() const {
    if (!m_isMachineConstraintPopoverInitialized || !m_machineConstraintEdited || !m_machineConstraintCurrentValid) {
        return false;
    }
    return m_machineConstraintCurrentExpr != m_machineConstraintOriginalExpr;
}

void FactoryNodeEditor::revertActiveParamEdit() {
    if (!m_activeParamEdit.active) {
        return;
    }
    ActiveParamEdit pending = std::move(m_activeParamEdit);
    m_activeParamEdit = ActiveParamEdit{};
    if (!pending.dirty) {
        return;
    }
    if (pending.isFormulaMode) {
        if (pending.isGlobal) {
            applyLiveGlobalFormula(pending.paramId, pending.originalFormula);
        } else {
            applyLiveParamFormula(pending.nodeId, pending.paramId, pending.originalFormula);
        }
    } else if (pending.originalStoredValue.has_value()) {
        if (pending.isGlobal) {
            applyLiveGlobalValue(pending.paramId, *pending.originalStoredValue);
        } else {
            applyLiveParamValue(pending.nodeId, pending.paramId, *pending.originalStoredValue);
        }
    }
}

void FactoryNodeEditor::commitActiveParamEdit() {
    if (!m_activeParamEdit.active) {
        return;
    }
    ActiveParamEdit pending = std::move(m_activeParamEdit);
    m_activeParamEdit = ActiveParamEdit{};
    m_paramMathSession.edited = false;

    if (!pending.dirty) {
        return;
    }

    if (pending.isFormulaMode) {
        const bool changedFromOriginal = (pending.originalFormula != pending.currentFormula);
        if (pending.isGlobal) {
            if (!m_graph->getGameData().findGlobal(pending.paramId)) {
                return;
            }
            if (changedFromOriginal) {
                executeCommand(SetGlobalParamCommand::forFormula(
                    pending.paramId, pending.originalFormula, pending.currentFormula));
            } else if (m_graph->getNodes().size() >= 1000) {
                runSolve(/*updateDebugTiming=*/false);
            }
            return;
        }
        if (!m_graph->getNode(pending.nodeId)) {
            return;
        }
        if (changedFromOriginal) {
            executeCommand(ChangeNodeParamCommand::forFormula(
                pending.nodeId, pending.paramId, pending.originalFormula, pending.currentFormula));
        } else if (m_graph->getNodes().size() >= 1000) {
            runSolve(/*updateDebugTiming=*/false);
        }
        return;
    }

    const bool changedFromOriginal =
        !pending.originalStoredValue.has_value() ||
        (*pending.originalStoredValue != pending.currentValue);

    if (pending.isGlobal) {
        if (!m_graph->getGameData().findGlobal(pending.paramId)) {
            return;
        }
        if (changedFromOriginal) {
            executeCommand(std::make_unique<SetGlobalParamCommand>(
                pending.paramId,
                pending.originalStoredValue,
                pending.currentValue));
        } else if (m_graph->getNodes().size() >= 1000) {
            runSolve(/*updateDebugTiming=*/false);
        }
        return;
    }

    Node* node = m_graph->getNode(pending.nodeId);
    if (!node) {
        return;
    }

    if (changedFromOriginal) {
        executeCommand(std::make_unique<ChangeNodeParamCommand>(
            pending.nodeId,
            pending.paramId,
            pending.originalStoredValue,
            pending.currentValue));
    } else if (m_graph->getNodes().size() >= 1000) {
        runSolve(/*updateDebugTiming=*/false);
    }
}

void FactoryNodeEditor::commitActivePinConstraintEdit() {
    if (!hasPendingPinConstraintEdit()) {
        return;
    }
    const std::string originalExpr = m_contextPinOriginalExpr;
    const gamedata::RateUnit originalUnit = m_contextPinOriginalUnit;
    const std::string currentExpr = m_contextPinCurrentExpr;
    const gamedata::RateUnit currentUnit = m_graph->getRateUnit();
    m_contextPinOriginalExpr = currentExpr;
    m_contextPinOriginalUnit = currentUnit;
    m_contextPinInitialEditExpr = currentExpr;
    m_contextPinEdited = false;
    m_pinMathSession.edited = false;
    if (auto port = m_graph->getPort(IdUtils::fromPinId(m_contextPinId))) {
        executeCommand(std::make_unique<SetPortConstraintCommand>(
            port->id, originalExpr, originalUnit, currentExpr, currentUnit));
    }
}

void FactoryNodeEditor::commitActiveMachineConstraintEdit() {
    if (!m_isMachineConstraintPopoverInitialized || !m_machineConstraintEdited || !m_machineConstraintCurrentValid ||
        m_machineConstraintCurrentExpr == m_machineConstraintOriginalExpr) {
        return;
    }
    const std::string originalExpr = m_machineConstraintOriginalExpr;
    const std::string currentExpr = m_machineConstraintCurrentExpr;
    m_machineConstraintOriginalExpr = currentExpr;
    m_machineConstraintEdited = false;
    m_machineMathSession.edited = false;
    if (auto node = m_graph->getNode(m_machineConstraintNodeId)) {
        executeCommand(std::make_unique<SetNodeMachineConstraintCommand>(
            node->id, originalExpr, currentExpr));
    }
}

void FactoryNodeEditor::commitPendingEdits() {
    commitActiveParamEdit();
    commitActivePinConstraintEdit();
    commitActiveMachineConstraintEdit();
}

void FactoryNodeEditor::commitActiveGlobalParamEdit() {
    if (m_activeParamEdit.active && m_activeParamEdit.isGlobal) {
        commitActiveParamEdit();
    }
}

void FactoryNodeEditor::applyLiveParamValue(
    uint64_t nodeId,
    const std::string& paramId,
    const gamedata::ParamValue& value) {
    if (!m_graph->setNodeParam(nodeId, paramId, value)) {
        return;
    }
    if (m_graph->getNodes().size() < 1000) {
        runSolve(/*updateDebugTiming=*/false);
    }
}

void FactoryNodeEditor::applyLiveGlobalValue(
    const std::string& paramId,
    const gamedata::ParamValue& value) {
    if (!m_graph->setGlobalParam(paramId, value)) {
        return;
    }
    if (m_graph->getNodes().size() < 1000) {
        runSolve(/*updateDebugTiming=*/false);
    }
}

void FactoryNodeEditor::applyLiveParamFormula(
    uint64_t nodeId,
    const std::string& paramId,
    const std::optional<std::string>& formula) {
    if (!m_graph->setNodeParamExpr(nodeId, paramId, formula)) {
        return;
    }
    if (m_graph->getNodes().size() < 1000) {
        runSolve(/*updateDebugTiming=*/false);
    }
}

void FactoryNodeEditor::applyLiveGlobalFormula(
    const std::string& paramId,
    const std::optional<std::string>& formula) {
    if (!m_graph->setGlobalParamExpr(paramId, formula)) {
        return;
    }
    if (m_graph->getNodes().size() < 1000) {
        runSolve(/*updateDebugTiming=*/false);
    }
}

void FactoryNodeEditor::executeParamChangeCommand(
    uint64_t nodeId,
    const std::string& paramId,
    const gamedata::ParamValue& newValue) {
    commitActiveParamEdit();
    Node* node = m_graph->getNode(nodeId);
    if (!node) {
        return;
    }
    std::optional<gamedata::ParamValue> oldRaw;
    if (auto it = node->params.find(paramId); it != node->params.end()) {
        oldRaw = it->second;
    }
    if (!oldRaw.has_value() || *oldRaw != newValue) {
        executeCommand(std::make_unique<ChangeNodeParamCommand>(
            nodeId, paramId, oldRaw, newValue));
    }
}

void FactoryNodeEditor::executeGlobalChangeCommand(
    const std::string& paramId,
    const gamedata::ParamValue& newValue) {
    commitActiveParamEdit();
    if (!m_graph->getGameData().findGlobal(paramId)) {
        return;
    }
    std::optional<gamedata::ParamValue> oldRaw;
    const auto& globals = m_graph->getGlobals();
    if (auto it = globals.find(paramId); it != globals.end()) {
        oldRaw = it->second;
    }
    if (!oldRaw.has_value() || *oldRaw != newValue) {
        executeCommand(std::make_unique<SetGlobalParamCommand>(
            paramId, oldRaw, newValue));
    }
}

void FactoryNodeEditor::executeParamFormulaCommand(
    uint64_t nodeId,
    const std::string& paramId,
    const std::optional<std::string>& newFormula) {
    commitActiveParamEdit();
    if (!m_graph->getNode(nodeId)) {
        return;
    }
    const std::optional<std::string> oldFormula = m_graph->getNodeParamExpr(nodeId, paramId);
    if (oldFormula != newFormula) {
        executeCommand(ChangeNodeParamCommand::forFormula(nodeId, paramId, oldFormula, newFormula));
    }
}

void FactoryNodeEditor::executeGlobalFormulaCommand(
    const std::string& paramId,
    const std::optional<std::string>& newFormula) {
    commitActiveParamEdit();
    if (!m_graph->getGameData().findGlobal(paramId)) {
        return;
    }
    const std::optional<std::string> oldFormula = m_graph->getGlobalParamExpr(paramId);
    if (oldFormula != newFormula) {
        executeCommand(SetGlobalParamCommand::forFormula(paramId, oldFormula, newFormula));
    }
}

void FactoryNodeEditor::resetProjectGlobals() {
    commitActiveParamEdit();
    const auto& gameData = m_graph->getGameData();
    const auto& storedGlobals = m_graph->getGlobals();
    const auto& storedExprs = m_graph->getGlobalExprs();
    auto cmd = std::make_unique<CompositeCommand>(
        "Reset Project Globals", CommandFlags{true, false});
    for (const auto& gdef : gameData.globals) {
        auto valIt = storedGlobals.find(gdef.id);
        auto exprIt = storedExprs.find(gdef.id);
        if (valIt != storedGlobals.end() || exprIt != storedExprs.end()) {
            std::optional<gamedata::ParamValue> oldVal =
                (valIt != storedGlobals.end()) ? std::optional<gamedata::ParamValue>(valIt->second) : std::nullopt;
            std::optional<std::string> oldExpr =
                (exprIt != storedExprs.end()) ? std::optional<std::string>(exprIt->second) : std::nullopt;
            cmd->addCommand(SetGlobalParamCommand::createClear(
                gdef.id, std::move(oldVal), std::move(oldExpr)));
        }
    }
    executeCommand(std::move(cmd));
}

namespace {

void handleHoverTooltipText(
    const std::string& tooltip,
    std::string* hoveredTooltipOut,
    bool inNodeBody) {
    if (!ImGui::IsItemHovered() || tooltip.empty()) {
        return;
    }
    if (inNodeBody) {
        if (hoveredTooltipOut) {
            *hoveredTooltipOut = tooltip;
        }
    } else {
        ImGui::SetTooltip("%s", tooltip.c_str());
    }
}

void handleHoverParamTooltip(
    const gamedata::ParameterDef& pdef,
    std::string* hoveredTooltipOut,
    bool inNodeBody) {
    handleHoverTooltipText(pdef.tooltip, hoveredTooltipOut, inNodeBody);
}

template <typename OnSelectFn>
void renderChoiceListItems(
    const GameData& gameData,
    std::string_view iconPackageId,
    const gamedata::ParameterDef& pdef,
    const gamedata::EvaluatedParamUi& ui,
    const gamedata::ParamValue& currentVal,
    bool closePopupOnSelect,
    OnSelectFn&& onSelect) {
    std::optional<std::string> curKey = currentVal.isString()
        ? std::optional<std::string>(currentVal.asString())
        : std::nullopt;

    if (pdef.allow_none) {
        bool isNoneSelected = !curKey.has_value();
        if (ImGui::Selectable("(None)", isNoneSelected)) {
            if (!isNoneSelected) {
                onSelect(gamedata::ParamValue::null());
            }
            if (closePopupOnSelect) {
                ImGui::CloseCurrentPopup();
            }
        }
        if (isNoneSelected) {
            ImGui::SetItemDefaultFocus();
        }
    }

    if (pdef.type == gamedata::ParameterType::Enum) {
        const gamedata::OptionSet* os = gameData.findOptionSet(pdef.option_set);
        if (ui.allowed_options.empty() && !pdef.allow_none) {
            ImGui::TextDisabled("(No allowed options)");
        }
        const float iconSz = ImGui::GetFontSize();
        int selectedIdx = -1;
        if (curKey.has_value()) {
            for (size_t i = 0; i < ui.allowed_options.size(); ++i) {
                if (ui.allowed_options[i] == *curKey) {
                    selectedIdx = static_cast<int>(i);
                    break;
                }
            }
        }
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(ui.allowed_options.size()));
        if (selectedIdx >= 0) {
            clipper.IncludeItemByIndex(selectedIdx);
        }
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const std::string& key = ui.allowed_options[static_cast<size_t>(i)];
                bool selected = curKey.has_value() && (*curKey == key);
                std::string disp = getOptionDisplayLabel(os, key);
                ImGui::PushID(key.c_str());
                bool rowHovered = false;
                if (ImTextureID optTex = IconCache::instance().getOptionIconIfReady(
                        iconPackageId, pdef.option_set, key);
                    optTex != 0) {
                    ImGui::Image(optTex, ImVec2(iconSz, iconSz));
                    rowHovered |= ImGui::IsItemHovered();
                    ImGui::SameLine();
                }
                if (ImGui::Selectable(disp.c_str(), selected)) {
                    if (!selected) {
                        onSelect(gamedata::ParamValue::string(key));
                    }
                    if (closePopupOnSelect) {
                        ImGui::CloseCurrentPopup();
                    }
                }
                rowHovered |= ImGui::IsItemHovered();
                if (rowHovered && os) {
                    if (const auto* optDef = os->findOption(key); optDef && !optDef->tooltip.empty()) {
                        ImGui::SetTooltip("%s", optDef->tooltip.c_str());
                    }
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
                ImGui::PopID();
            }
        }
    } else if (pdef.type == gamedata::ParameterType::ResourceChoice) {
        if (ui.allowed_resources.empty() && !pdef.allow_none) {
            ImGui::TextDisabled("(No allowed resources)");
        }
        const float iconSz = ImGui::GetFontSize();
        int selectedIdx = -1;
        if (curKey.has_value()) {
            for (size_t i = 0; i < ui.allowed_resources.size(); ++i) {
                if (ui.allowed_resources[i] == *curKey) {
                    selectedIdx = static_cast<int>(i);
                    break;
                }
            }
        }
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(ui.allowed_resources.size()));
        if (selectedIdx >= 0) {
            clipper.IncludeItemByIndex(selectedIdx);
        }
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const std::string& resId = ui.allowed_resources[static_cast<size_t>(i)];
                bool selected = curKey.has_value() && (*curKey == resId);
                const Resource* res = gameData.findResource(resId);
                std::string disp = getResourceDisplayName(gameData, resId);
                ImGui::PushID(resId.c_str());
                if (res) {
                    ImTextureID resTex = IconCache::instance().getResourceIcon(iconPackageId, *res);
                    if (resTex != 0) {
                        ImGui::Image(resTex, ImVec2(iconSz, iconSz));
                        ImGui::SameLine();
                    }
                }
                if (ImGui::Selectable(disp.c_str(), selected)) {
                    if (!selected) {
                        onSelect(gamedata::ParamValue::string(resId));
                    }
                    if (closePopupOnSelect) {
                        ImGui::CloseCurrentPopup();
                    }
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
                ImGui::PopID();
            }
        }
    }
}

template <typename OnSelectFn>
void renderSlotListItems(
    const GameData& gameData,
    std::string_view iconPackageId,
    const gamedata::ParameterDef& pdef,
    const gamedata::EvaluatedParamUi& ui,
    const gamedata::ParamValue::SlotsArray& curSlots,
    size_t slotIdx,
    OnSelectFn&& onSelect) {
    if (slotIdx >= curSlots.size()) {
        return;
    }
    const gamedata::OptionSet* os = gameData.findOptionSet(pdef.option_set);
    const std::optional<std::string>& curKey = curSlots[slotIdx];

    if (pdef.allow_empty) {
        bool isEmptySelected = !curKey.has_value() || curKey->empty();
        if (ImGui::Selectable("(Empty)", isEmptySelected)) {
            if (!isEmptySelected) {
                gamedata::ParamValue::SlotsArray next = curSlots;
                next[slotIdx] = std::nullopt;
                onSelect(gamedata::ParamValue::slots(std::move(next)));
            }
            ImGui::CloseCurrentPopup();
        }
        if (isEmptySelected) {
            ImGui::SetItemDefaultFocus();
        }
    }

    if (ui.allowed_options.empty() && !pdef.allow_empty) {
        ImGui::TextDisabled("(No allowed options)");
    }
    const float iconSz = ImGui::GetFontSize();
    int selectedIdx = -1;
    if (curKey.has_value()) {
        for (size_t i = 0; i < ui.allowed_options.size(); ++i) {
            if (ui.allowed_options[i] == *curKey) {
                selectedIdx = static_cast<int>(i);
                break;
            }
        }
    }
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(ui.allowed_options.size()));
    if (selectedIdx >= 0) {
        clipper.IncludeItemByIndex(selectedIdx);
    }
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const std::string& key = ui.allowed_options[static_cast<size_t>(i)];
            bool selected = curKey.has_value() && (*curKey == key);
            std::string disp = getOptionDisplayLabel(os, key);
            ImGui::PushID(key.c_str());
            bool rowHovered = false;
            if (ImTextureID optTex = IconCache::instance().getOptionIconIfReady(
                    iconPackageId, pdef.option_set, key);
                optTex != 0) {
                ImGui::Image(optTex, ImVec2(iconSz, iconSz));
                rowHovered |= ImGui::IsItemHovered();
                ImGui::SameLine();
            }
            if (ImGui::Selectable(disp.c_str(), selected)) {
                if (!selected) {
                    gamedata::ParamValue::SlotsArray next = curSlots;
                    next[slotIdx] = key;
                    onSelect(gamedata::ParamValue::slots(std::move(next)));
                }
                ImGui::CloseCurrentPopup();
            }
            rowHovered |= ImGui::IsItemHovered();
            if (rowHovered && os) {
                if (const auto* optDef = os->findOption(key); optDef && !optDef->tooltip.empty()) {
                    ImGui::SetTooltip("%s", optDef->tooltip.c_str());
                }
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
            ImGui::PopID();
        }
    }
}

} // namespace

void FactoryNodeEditor::drawNodeParameters(
    uint64_t nodeId,
    bool onlyBodyPlacement,
    bool inNodeBody,
    float itemWidth,
    std::string* hoveredTooltipOut) {
    Node* node = m_graph->getNode(nodeId);
    if (!node || node->is_unresolved) {
        return;
    }

    const auto& gameData = m_graph->getGameData();
    const gamedata::NodeEval* eval = m_graph->getNodeEval(nodeId);
    std::vector<const gamedata::ParameterDef*> allDefs = collectProfileParamDefs(gameData, *node);

    struct VisibleParamEntry {
        const gamedata::ParameterDef* def;
        gamedata::EvaluatedParamUi ui;
    };

    std::vector<VisibleParamEntry> visibleParams;
    for (const auto* pdef : allDefs) {
        if (onlyBodyPlacement && pdef->ui.placement != gamedata::UiPlacement::Body) {
            continue;
        }
        gamedata::EvaluatedParamUi ui = resolveEffectiveParamUi(gameData, eval, *pdef);
        if (!ui.visible) {
            continue;
        }
        visibleParams.push_back(VisibleParamEntry{pdef, std::move(ui)});
    }

    if (visibleParams.empty()) {
        if (!inNodeBody && !onlyBodyPlacement) {
            ImGui::TextDisabled("No visible parameters.");
        }
        return;
    }

    if (onlyBodyPlacement) {
        for (const auto& vp : visibleParams) {
            Node* curNode = m_graph->getNode(nodeId);
            if (!curNode) break;
            drawSingleParameterWidget(*curNode, *vp.def, vp.ui, inNodeBody, itemWidth, hoveredTooltipOut);
        }
        return;
    }

    // Group parameters by ui.group in first-appearance order
    std::vector<std::string> groupOrder;
    std::unordered_map<std::string, std::vector<size_t>> groupedIndices;
    for (size_t i = 0; i < visibleParams.size(); ++i) {
        const std::string& grp = visibleParams[i].def->ui.group;
        if (!groupedIndices.contains(grp)) {
            groupOrder.push_back(grp);
        }
        groupedIndices[grp].push_back(i);
    }

    for (size_t gi = 0; gi < groupOrder.size(); ++gi) {
        const std::string& grp = groupOrder[gi];
        if (!grp.empty()) {
            if (gi > 0) {
                ImGui::Spacing();
            }
            ImGui::TextDisabled("%s", grp.c_str());
            ImGui::Separator();
        }
        for (size_t idx : groupedIndices[grp]) {
            Node* curNode = m_graph->getNode(nodeId);
            if (!curNode) return;
            drawSingleParameterWidget(*curNode, *visibleParams[idx].def, visibleParams[idx].ui,
                                      inNodeBody, itemWidth, hoveredTooltipOut);
        }
    }
}

void FactoryNodeEditor::drawSingleParameterWidget(
    const Node& node,
    const gamedata::ParameterDef& pdef,
    const gamedata::EvaluatedParamUi& rawUi,
    bool inNodeBody,
    float itemWidth,
    std::string* hoveredTooltipOut) {
    drawParameterWidget(false, node.id, pdef, rawUi, inNodeBody, itemWidth, hoveredTooltipOut);
}

void FactoryNodeEditor::drawParameterWidget(
    bool isGlobal,
    uint64_t nodeId,
    const gamedata::ParameterDef& pdef,
    const gamedata::EvaluatedParamUi& rawUi,
    bool inNodeBody,
    float itemWidth,
    std::string* hoveredTooltipOut) {
    const Node* node = nullptr;
    const gamedata::NodeEval* eval = nullptr;
    if (!isGlobal) {
        node = m_graph->getNode(nodeId);
        if (!node) {
            return;
        }
        eval = m_graph->getNodeEval(nodeId);
    }

    ImGui::PushID(pdef.id.c_str());
    gamedata::EvaluatedParamUi ui = rawUi;
    if (ui.has_min && ui.has_max && ui.min_val > ui.max_val) {
        ui.has_min = false;
        ui.has_max = false;
        ui.min_val = 0.0;
        ui.max_val = 0.0;
    }
    const auto& gameData = m_graph->getGameData();
    gamedata::ParamValue currentVal = isGlobal
        ? resolveEffectiveGlobalValue(*m_graph, pdef)
        : resolveEffectiveParamValue(*node, eval, pdef);

    const bool hasBounded = ui.has_min && ui.has_max && (ui.min_val < ui.max_val);
    const gamedata::UiWidget widget = normalizeWidgetForType(pdef.type, pdef.ui.widget, hasBounded);
    const std::string baseLabel = pdef.label.empty() ? pdef.id : pdef.label;
    const std::string fullLabel = pdef.unit.empty() ? baseLabel : (baseLabel + " (" + pdef.unit + ")");

    auto lookupStoredOriginal = [&]() -> std::optional<gamedata::ParamValue> {
        if (isGlobal) {
            const auto& globals = m_graph->getGlobals();
            if (auto it = globals.find(pdef.id); it != globals.end()) {
                return it->second;
            }
            return std::nullopt;
        }
        if (const Node* n = m_graph->getNode(nodeId)) {
            if (auto it = n->params.find(pdef.id); it != n->params.end()) {
                return it->second;
            }
        }
        return std::nullopt;
    };

    auto isSameActiveEdit = [&]() -> bool {
        return m_activeParamEdit.active &&
               m_activeParamEdit.isGlobal == isGlobal &&
               (isGlobal || m_activeParamEdit.nodeId == nodeId) &&
               m_activeParamEdit.paramId == pdef.id;
    };

    auto applyLive = [&](const gamedata::ParamValue& v) {
        if (isGlobal) {
            applyLiveGlobalValue(pdef.id, v);
        } else {
            applyLiveParamValue(nodeId, pdef.id, v);
        }
    };

    auto commitDiscrete = [&](const gamedata::ParamValue& v) {
        if (isGlobal) {
            executeGlobalChangeCommand(pdef.id, v);
        } else {
            executeParamChangeCommand(nodeId, pdef.id, v);
        }
    };

    auto lookupStoredFormula = [&]() -> std::optional<std::string> {
        if (isGlobal) {
            return m_graph->getGlobalParamExpr(pdef.id);
        }
        return m_graph->getNodeParamExpr(nodeId, pdef.id);
    };

    auto applyLiveFormula = [&](const std::optional<std::string>& formula) {
        if (isGlobal) {
            applyLiveGlobalFormula(pdef.id, formula);
        } else {
            applyLiveParamFormula(nodeId, pdef.id, formula);
        }
    };

    auto commitDiscreteFormula = [&](const std::string& formula) {
        if (isGlobal) {
            executeGlobalFormulaCommand(pdef.id, formula);
        } else {
            executeParamFormulaCommand(nodeId, pdef.id, formula);
        }
    };

    auto handleMathScalarResult = [&](const MathScalarWidgetResult& wres) {
        if (inNodeBody && hoveredTooltipOut && !wres.hovered_tooltip.empty()) {
            *hoveredTooltipOut = wres.hovered_tooltip;
        }
        if (wres.discrete_commit) {
            commitDiscreteFormula(wres.formula);
            return;
        }
        if (wres.activated) {
            if (m_activeParamEdit.active && !isSameActiveEdit()) {
                commitActiveParamEdit();
            }
            if (!m_activeParamEdit.active) {
                m_activeParamEdit.active = true;
                m_activeParamEdit.isGlobal = isGlobal;
                m_activeParamEdit.isFormulaMode = true;
                m_activeParamEdit.nodeId = isGlobal ? 0 : nodeId;
                m_activeParamEdit.paramId = pdef.id;
                m_activeParamEdit.originalStoredValue = lookupStoredOriginal();
                m_activeParamEdit.originalFormula = lookupStoredFormula();
                m_activeParamEdit.currentFormula = m_activeParamEdit.originalFormula;
                m_activeParamEdit.currentValue = currentVal;
                m_activeParamEdit.dirty = false;
            }
        }
        if (wres.live_changed) {
            if (!isSameActiveEdit()) {
                if (m_activeParamEdit.active) {
                    commitActiveParamEdit();
                }
                m_activeParamEdit.active = true;
                m_activeParamEdit.isGlobal = isGlobal;
                m_activeParamEdit.isFormulaMode = true;
                m_activeParamEdit.nodeId = isGlobal ? 0 : nodeId;
                m_activeParamEdit.paramId = pdef.id;
                m_activeParamEdit.originalStoredValue = lookupStoredOriginal();
                m_activeParamEdit.originalFormula = lookupStoredFormula();
            }
            m_activeParamEdit.currentFormula = wres.formula;
            m_activeParamEdit.currentValue = gamedata::ParamValue::number(wres.value);
            m_activeParamEdit.dirty = true;
            applyLiveFormula(wres.formula);
        }
        if (wres.cancelled) {
            if (isSameActiveEdit()) {
                revertActiveParamEdit();
            }
        } else if (wres.committed) {
            if (!isSameActiveEdit()) {
                commitDiscreteFormula(wres.formula);
            } else {
                m_activeParamEdit.currentFormula = wres.formula;
                m_activeParamEdit.currentValue = gamedata::ParamValue::number(wres.value);
                m_activeParamEdit.dirty = true;
                commitActiveParamEdit();
            }
        } else if (wres.deactivated && isSameActiveEdit() && !m_activeParamEdit.dirty) {
            m_activeParamEdit = ActiveParamEdit{};
        }
    };

    auto drawInlineRowLabel = [&](float totalW, float labelFraction) -> float {
        const float lblW = std::max(32.0f, std::floor(totalW * labelFraction));
        const float gap = 4.0f;
        const std::string trunc = truncateTextToWidth(baseLabel, lblW);
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", trunc.c_str());
        handleHoverParamTooltip(pdef, hoveredTooltipOut, true);
        ImGui::SetCursorScreenPos(ImVec2(pos.x + lblW + gap, pos.y));
        return std::max(36.0f, totalW - lblW - gap);
    };

    switch (pdef.type) {
        case gamedata::ParameterType::Number: {
            float controlWidth = itemWidth;
            if (inNodeBody) {
                controlWidth = drawInlineRowLabel(itemWidth > 0.0f ? itemWidth : 148.0f, 0.42f);
            } else {
                ImGui::TextUnformatted(fullLabel.c_str());
                handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);
            }

            const double fallbackVal = (currentVal.isNumber() && std::isfinite(currentVal.asNumber()))
                ? expr::normalizeZero(currentVal.asNumber())
                : 0.0;
            double val = fallbackVal;
            if (ui.has_min && val < ui.min_val) val = ui.min_val;
            if (ui.has_max && val > ui.max_val) val = ui.max_val;

            std::string fmt = sanitizeScalarFormat(pdef.ui.format.empty() ? "%.4g" : pdef.ui.format, false, false);
            double stepVal = (pdef.has_step && pdef.step > 0.0) ? pdef.step : 1.0;
            float dragSpeed = 0.25f;
            if (hasBounded) {
                dragSpeed = std::clamp(static_cast<float>((ui.max_val - ui.min_val) * 0.004), 0.001f, 1.0f);
                if (pdef.has_step && pdef.step >= dragSpeed && pdef.step <= (ui.max_val - ui.min_val) * 0.25) {
                    dragSpeed = static_cast<float>(pdef.step);
                }
            } else if (pdef.has_step && pdef.step > 0.0) {
                dragSpeed = static_cast<float>(pdef.step);
            }

            const std::optional<std::string> storedFormula = lookupStoredFormula();
            const std::string storedError = isGlobal
                ? m_graph->getGlobalParamExprError(pdef.id)
                : m_graph->getNodeParamExprError(nodeId, pdef.id);

            MathScalarWidgetConfig scfg;
            scfg.label = "##val";
            scfg.widget = widget;
            scfg.is_int = false;
            scfg.width = controlWidth;
            scfg.current_value = val;
            scfg.has_stored_formula = storedFormula.has_value();
            scfg.stored_formula = storedFormula.value_or("");
            scfg.stored_error = storedError;
            scfg.has_min = ui.has_min;
            scfg.has_max = ui.has_max;
            scfg.min_val = ui.min_val;
            scfg.max_val = ui.max_val;
            scfg.step = stepVal;
            scfg.drag_speed = dragSpeed;
            scfg.display_format = fmt;
            scfg.unit_suffix = pdef.unit;
            scfg.display_precision = m_graph->getDisplayPrecision();
            scfg.base_tooltip = pdef.tooltip;
            scfg.in_node_body = inNodeBody;

            handleMathScalarResult(drawMathScalarWidget(m_paramMathSession, scfg));
            break;
        }

        case gamedata::ParameterType::Int: {
            float controlWidth = itemWidth;
            if (inNodeBody) {
                controlWidth = drawInlineRowLabel(itemWidth > 0.0f ? itemWidth : 148.0f, 0.42f);
            } else {
                ImGui::TextUnformatted(fullLabel.c_str());
                handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);
            }

            int64_t val64 = currentVal.isNumber() ? std::llround(currentVal.asNumber()) : 0;
            const int64_t min64 = ui.has_min ? std::llround(ui.min_val) : std::numeric_limits<int64_t>::min();
            const int64_t max64 = ui.has_max ? std::llround(ui.max_val) : std::numeric_limits<int64_t>::max();
            val64 = std::clamp(val64, min64, max64);
            const int64_t step64 = (pdef.has_step && pdef.step >= 1.0)
                ? std::max<int64_t>(1, std::llround(pdef.step))
                : 1;

            constexpr int64_t kI32Min = std::numeric_limits<int32_t>::min();
            constexpr int64_t kI32Max = std::numeric_limits<int32_t>::max();
            const bool useS32 = (val64 >= kI32Min && val64 <= kI32Max) &&
                                (!ui.has_min || min64 >= kI32Min) &&
                                (!ui.has_max || max64 <= kI32Max);
            std::string fmt = sanitizeScalarFormat(pdef.ui.format, true, !useS32);

            const std::optional<std::string> storedFormula = lookupStoredFormula();
            const std::string storedError = isGlobal
                ? m_graph->getGlobalParamExprError(pdef.id)
                : m_graph->getNodeParamExprError(nodeId, pdef.id);

            MathScalarWidgetConfig scfg;
            scfg.label = "##val";
            scfg.widget = widget;
            scfg.is_int = true;
            scfg.width = controlWidth;
            scfg.current_value = static_cast<double>(val64);
            scfg.has_stored_formula = storedFormula.has_value();
            scfg.stored_formula = storedFormula.value_or("");
            scfg.stored_error = storedError;
            scfg.has_min = ui.has_min;
            scfg.has_max = ui.has_max;
            scfg.min_val = static_cast<double>(min64);
            scfg.max_val = static_cast<double>(max64);
            scfg.step = static_cast<double>(step64);
            scfg.drag_speed = 0.25f;
            scfg.display_format = fmt;
            scfg.unit_suffix = pdef.unit;
            scfg.display_precision = m_graph->getDisplayPrecision();
            scfg.base_tooltip = pdef.tooltip;
            scfg.in_node_body = inNodeBody;

            handleMathScalarResult(drawMathScalarWidget(m_paramMathSession, scfg));
            break;
        }

        case gamedata::ParameterType::Bool: {
            bool bVal = currentVal.isBool() ? currentVal.asBool() : false;
            const std::string cbLabel = inNodeBody
                ? truncateTextToWidth(baseLabel, std::max(32.0f, (itemWidth > 0.0f ? itemWidth : 148.0f) - 22.0f))
                : fullLabel;
            if (ImGui::Checkbox(cbLabel.c_str(), &bVal)) {
                commitDiscrete(gamedata::ParamValue::boolean(bVal));
            }
            handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);
            break;
        }

        case gamedata::ParameterType::Enum:
        case gamedata::ParameterType::ResourceChoice: {
            float controlWidth = itemWidth;
            if (inNodeBody && !isGlobal) {
                controlWidth = drawInlineRowLabel(itemWidth > 0.0f ? itemWidth : 114.0f, 0.58f);
            } else {
                ImGui::TextUnformatted(inNodeBody ? baseLabel.c_str() : fullLabel.c_str());
                handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);
            }

            std::optional<std::string> curKey = currentVal.isString()
                ? std::optional<std::string>(currentVal.asString())
                : std::nullopt;
            std::string preview;
            if (!curKey.has_value()) {
                preview = "(None)";
            } else if (pdef.type == gamedata::ParameterType::Enum) {
                preview = getOptionDisplayLabel(gameData.findOptionSet(pdef.option_set), *curKey);
            } else {
                preview = getResourceDisplayName(gameData, *curKey);
            }
            if (preview.empty()) {
                preview = "(None available)";
            }

            ImTextureID selectedTex = 0;
            if (pdef.type == gamedata::ParameterType::Enum && curKey.has_value()) {
                selectedTex = IconCache::instance().getOptionIconIfReady(
                    m_iconPackageId, pdef.option_set, *curKey);
            }
            const float frameH = ImGui::GetFrameHeight();
            const float spacing = ImGui::GetStyle().ItemSpacing.x;

            const gamedata::OptionSet* enumOptionSet = (pdef.type == gamedata::ParameterType::Enum)
                ? gameData.findOptionSet(pdef.option_set)
                : nullptr;
            auto handleEnumComboHover = [&]() {
                if (ImGui::IsItemHovered()) {
                    handleHoverTooltipText(
                        buildEnumComboTooltipText(pdef, enumOptionSet, curKey),
                        hoveredTooltipOut, inNodeBody);
                }
            };

            if (inNodeBody && !isGlobal) {
                float btnWidth = (controlWidth > 0.0f ? controlWidth : 86.0f);
                if (selectedTex != 0) {
                    const float iconH = std::min(frameH, 16.0f);
                    ImGui::Image(selectedTex, ImVec2(iconH, iconH));
                    handleEnumComboHover();
                    ImGui::SameLine(0.0f, 3.0f);
                    btnWidth = std::max(32.0f, btnWidth - (iconH + 3.0f));
                }
                const std::string truncPrev = truncateTextToWidth(preview, std::max(16.0f, btnWidth - 8.0f));
                std::string btnText = truncPrev + "##choice";
                if (ImGui::Button(btnText.c_str(), ImVec2(btnWidth, 0.0f))) {
                    ImVec2 bl(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y);
                    m_pendingBodyParamPopup = PendingParamPopup{
                        true, nodeId, pdef.id, -1, ed::CanvasToScreen(bl)};
                }
                handleEnumComboHover();
            } else {
                float comboWidth = itemWidth;
                if (selectedTex != 0) {
                    ImGui::Image(selectedTex, ImVec2(frameH, frameH));
                    handleEnumComboHover();
                    ImGui::SameLine();
                    if (comboWidth > 0.0f) {
                        comboWidth = std::max(40.0f, comboWidth - (frameH + spacing));
                    }
                }
                ImGui::SetNextItemWidth(comboWidth);
                if (ImGui::BeginCombo("##val", preview.c_str())) {
                    renderChoiceListItems(
                        gameData, m_iconPackageId, pdef, ui, currentVal, false,
                        [&](const gamedata::ParamValue& chosen) {
                            commitDiscrete(chosen);
                        });
                    ImGui::EndCombo();
                }
                handleEnumComboHover();
            }
            break;
        }

        case gamedata::ParameterType::Slots: {
            const size_t slotCount = ui.slot_count;
            if (!inNodeBody) {
                ImGui::TextUnformatted(fullLabel.c_str());
                handleHoverParamTooltip(pdef, hoveredTooltipOut, false);
            }
            if (slotCount == 0) {
                ImGui::TextDisabled("(0 slots)");
                break;
            }

            gamedata::ParamValue::SlotsArray curSlots;
            if (currentVal.isSlots()) {
                curSlots = currentVal.asSlots();
            }
            curSlots.resize(slotCount, std::nullopt);

            const gamedata::OptionSet* os = gameData.findOptionSet(pdef.option_set);
            const ImGuiStyle& style = ImGui::GetStyle();
            const float availW = (itemWidth > 0.0f) ? itemWidth : ImGui::GetContentRegionAvail().x;
            const float frameH = ImGui::GetFrameHeight();

            if (inNodeBody && !isGlobal) {
                // Single-row compact slot chips strictly fitting within kBodyRowHeight (D-UI-14)
                const float chipH = std::min(18.0f, frameH);
                const float gap = 2.0f;
                const float maxChipsW = availW;
                const float chipW = std::clamp((maxChipsW - gap * static_cast<float>(slotCount - 1)) /
                                               static_cast<float>(slotCount), 18.0f, 36.0f);
                float usedW = 0.0f;
                for (size_t i = 0; i < slotCount; ++i) {
                    if (i > 0) {
                        if (usedW + gap + chipW > maxChipsW + 0.5f) break;
                        ImGui::SameLine(0.0f, gap);
                        usedW += gap;
                    }
                    ImGui::PushID(static_cast<int>(i));
                    const bool hasSlotKey = curSlots[i].has_value() && !curSlots[i]->empty();
                    const std::string slotLabel = hasSlotKey ? getOptionDisplayLabel(os, *curSlots[i]) : "-";
                    const ImTextureID slotTex = hasSlotKey
                        ? IconCache::instance().getOptionIconIfReady(m_iconPackageId, pdef.option_set, *curSlots[i])
                        : 0;
                    const ImVec2 cPos = ImGui::GetCursorScreenPos();
                    if (ImGui::Button("##slot_compact", ImVec2(chipW, chipH))) {
                        ImVec2 bl(cPos.x, cPos.y + chipH);
                        m_pendingBodyParamPopup = PendingParamPopup{
                            true, nodeId, pdef.id, static_cast<int>(i), ed::CanvasToScreen(bl)};
                    }
                    if (ImDrawList* dl = ImGui::GetWindowDrawList()) {
                        if (slotTex != 0) {
                            const float iSz = std::min(chipW - 4.0f, chipH - 2.0f);
                            dl->AddImage(slotTex,
                                         ImVec2(cPos.x + (chipW - iSz) * 0.5f, cPos.y + (chipH - iSz) * 0.5f),
                                         ImVec2(cPos.x + (chipW + iSz) * 0.5f, cPos.y + (chipH + iSz) * 0.5f));
                        } else {
                            const std::string shortLbl = truncateTextToWidth(slotLabel, chipW - 4.0f);
                            const ImVec2 tSz = ImGui::CalcTextSize(shortLbl.c_str());
                            dl->AddText(ImVec2(cPos.x + (chipW - tSz.x) * 0.5f, cPos.y + (chipH - tSz.y) * 0.5f),
                                        ImGui::GetColorU32(hasSlotKey ? ImGuiCol_Text : ImGuiCol_TextDisabled),
                                        shortLbl.c_str());
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        handleHoverTooltipText(
                            buildSlotChipTooltipText(pdef, os, curSlots[i]),
                            hoveredTooltipOut, true);
                    }
                    ImGui::PopID();
                    usedW += chipW;
                }
                break;
            }

            float lineUsedW = 0.0f;

            for (size_t i = 0; i < slotCount; ++i) {
                ImGui::PushID(static_cast<int>(i));
                const bool hasSlotKey = curSlots[i].has_value() && !curSlots[i]->empty();
                std::string slotLabel = hasSlotKey
                    ? getOptionDisplayLabel(os, *curSlots[i])
                    : "Empty";
                ImTextureID slotTex = hasSlotKey
                    ? IconCache::instance().getOptionIconIfReady(
                          m_iconPackageId, pdef.option_set, *curSlots[i])
                    : 0;
                std::string btnDisp = "[" + slotLabel + "]";
                float btnW = ImGui::CalcTextSize(btnDisp.c_str()).x + style.FramePadding.x * 2.0f;
                float itemW = btnW + (slotTex != 0 ? (frameH + style.ItemSpacing.x) : 0.0f);

                if (i > 0 && lineUsedW + style.ItemSpacing.x + itemW <= availW) {
                    ImGui::SameLine();
                    lineUsedW += style.ItemSpacing.x + itemW;
                } else {
                    lineUsedW = itemW;
                }

                auto handleSlotChipHover = [&]() {
                    if (ImGui::IsItemHovered()) {
                        handleHoverTooltipText(
                            buildSlotChipTooltipText(pdef, os, curSlots[i]),
                            hoveredTooltipOut, inNodeBody);
                    }
                };

                if (slotTex != 0) {
                    ImGui::Image(slotTex, ImVec2(frameH, frameH));
                    handleSlotChipHover();
                    ImGui::SameLine();
                }

                std::string btnId = btnDisp + "##slot";
                if (ImGui::Button(btnId.c_str())) {
                    ImGui::OpenPopup("##slot_picker");
                }
                handleSlotChipHover();

                if (ImGui::IsPopupOpen("##slot_picker")) {
                    ImGui::SetNextWindowSizeConstraints(ImVec2(180.0f, 0.0f), ImVec2(420.0f, 360.0f));
                }
                if (ImGui::BeginPopup("##slot_picker")) {
                    renderSlotListItems(
                        gameData, m_iconPackageId, pdef, ui, curSlots, i,
                        [&](const gamedata::ParamValue& chosenSlots) {
                            commitDiscrete(chosenSlots);
                        });
                    ImGui::EndPopup();
                }
                ImGui::PopID();
            }
            break;
        }
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawDeferredBodyParamPopup() {
    ed::Suspend();
    if (ImGui::IsPopupOpen("##body_param_popup")) {
        ImGui::SetNextWindowSizeConstraints(ImVec2(180.0f, 0.0f), ImVec2(420.0f, 360.0f));
    }
    if (ImGui::BeginPopup("##body_param_popup")) {
        const auto& gameData = m_graph->getGameData();
        const Node* node = m_graph->getNode(m_activeBodyParamPopup.nodeId);
        const gamedata::ParameterDef* pdef = gameData.findParameter(m_activeBodyParamPopup.paramId);
        if (!node || !pdef) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            ed::Resume();
            return;
        }
        const gamedata::NodeEval* eval = m_graph->getNodeEval(node->id);
        gamedata::EvaluatedParamUi ui = resolveEffectiveParamUi(gameData, eval, *pdef);
        if (!ui.visible) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            ed::Resume();
            return;
        }

        gamedata::ParamValue currentVal = resolveEffectiveParamValue(*node, eval, *pdef);
        if (pdef->type == gamedata::ParameterType::Slots && m_activeBodyParamPopup.slotIndex >= 0) {
            size_t slotIdx = static_cast<size_t>(m_activeBodyParamPopup.slotIndex);
            gamedata::ParamValue::SlotsArray curSlots;
            if (currentVal.isSlots()) {
                curSlots = currentVal.asSlots();
            }
            curSlots.resize(ui.slot_count, std::nullopt);
            if (slotIdx < ui.slot_count) {
                renderSlotListItems(
                    gameData, m_iconPackageId, *pdef, ui, curSlots, slotIdx,
                    [&](const gamedata::ParamValue& chosenSlots) {
                        executeParamChangeCommand(node->id, pdef->id, chosenSlots);
                    });
            } else {
                ImGui::CloseCurrentPopup();
            }
        } else if (pdef->type == gamedata::ParameterType::Enum ||
                   pdef->type == gamedata::ParameterType::ResourceChoice) {
            renderChoiceListItems(
                gameData, m_iconPackageId, *pdef, ui, currentVal, true,
                [&](const gamedata::ParamValue& chosen) {
                    executeParamChangeCommand(node->id, pdef->id, chosen);
                });
        }
        ImGui::EndPopup();
    }
    ed::Resume();
}


void FactoryNodeEditor::drawMachineSelectorRow(const Node& node, float comboWidth, const char* starButtonId) {
    const auto& gameData = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const float fontSize = ImGui::GetFontSize();

    std::vector<std::string> allowedMachines;
    if (const Recipe* nodeRec = gameData.findRecipe(node.selected_recipe_key)) {
        allowedMachines.reserve(nodeRec->compatible_machine_ids.size());
        for (const auto& mKey : nodeRec->compatible_machine_ids) {
            if (m_graph->isMachineVisibleForRecipe(mKey, node.selected_recipe_key)) {
                allowedMachines.push_back(mKey);
            }
        }
    }

    const bool isCurrentMachineValid =
        std::find(allowedMachines.begin(), allowedMachines.end(), node.machine_key) != allowedMachines.end();

    if (allowedMachines.size() > 1 || (!allowedMachines.empty() && !isCurrentMachineValid)) {
        std::string currentMachineName = node.machine_key;
        if (const Machine* currentMach = gameData.findMachine(node.machine_key)) {
            currentMachineName = currentMach->name;
        } else if (node.machine_key.empty()) {
            currentMachineName = "None";
        }

        const float starBtnSize = ImGui::GetFrameHeight();
        const float itemSpacing = ImGui::GetStyle().ItemSpacing.x;
        const float effectiveWidth = (comboWidth > 0.0f)
            ? comboWidth
            : std::max(80.0f, ImGui::GetContentRegionAvail().x - starBtnSize - itemSpacing);

        ImGui::SetNextItemWidth(effectiveWidth);
        if (ImGui::BeginCombo("##machine_selector", currentMachineName.c_str())) {
            std::vector<const Machine*> validMachines;
            validMachines.reserve(allowedMachines.size());
            int selectedIdx = -1;
            for (const auto& mKey : allowedMachines) {
                const Machine* machPtr = gameData.findMachine(mKey);
                if (!machPtr) continue;
                if (node.machine_key == mKey) {
                    selectedIdx = static_cast<int>(validMachines.size());
                }
                validMachines.push_back(machPtr);
            }

            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(validMachines.size()));
            if (selectedIdx >= 0) {
                clipper.IncludeItemByIndex(selectedIdx);
            }
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const Machine& machine = *validMachines[static_cast<size_t>(i)];
                    const bool isSelected = (node.machine_key == machine.id);

                    ImGui::PushID(machine.id.c_str());
                    ImGui::Image(
                        IconCache::instance().getMachineIcon(m_iconPackageId, machine),
                        ImVec2(fontSize, fontSize));
                    ImGui::SameLine();

                    if (ImGui::Selectable(machine.name.c_str(), isSelected)) {
                        if (node.machine_key != machine.id) {
                            executeCommand(std::make_unique<ChangeMachineCommand>(
                                node.id, node.machine_key, machine.id));
                        }
                    }

                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Speed: %.2fx", machine.speed);
                    }
                    if (isSelected) ImGui::SetItemDefaultFocus();
                    ImGui::PopID();
                }
            }
            ImGui::EndCombo();
        }

        ImGui::SameLine();
        const bool isPref = m_graph->isMachinePreferred(node.machine_key);
        if (ui_icons::starToggleButton(
                starButtonId,
                isPref,
                starBtnSize,
                ImGui::GetColorU32(pal.starPreferred),
                ImGui::GetColorU32(pal.textMuted))) {
            m_graph->setMachinePreferred(node.machine_key, !isPref);
            m_isDirty = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(isPref ? "Unmark as Preferred Default" : "Set as Preferred Default for new nodes");
        }
    } else {
        const Machine* machPtr = gameData.findMachine(node.machine_key);
        if (machPtr) {
            const std::string variantId = resolveNodeMachineVariantIconId(*m_graph, node);
            ImTextureID icon = variantId.empty()
                ? IconCache::instance().getMachineIcon(m_iconPackageId, *machPtr)
                : IconCache::instance().getMachineIcon(m_iconPackageId, *machPtr, variantId);
            ImGui::Image(icon, ImVec2(fontSize, fontSize));
            ImGui::SameLine();
            ImGui::TextUnformatted(machPtr->name.c_str());
        } else if (!node.machine_key.empty()) {
            ImGui::TextDisabled("%s", node.machine_key.c_str());
        } else {
            ImGui::TextDisabled("None");
        }
    }
}

