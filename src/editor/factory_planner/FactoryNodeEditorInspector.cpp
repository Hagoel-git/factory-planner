#define IMGUI_DEFINE_MATH_OPERATORS
#include "FactoryNodeEditor.h"
#include "FactoryNodeEditorInternal.h"
#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "common/NumberFormat.h"
#include "editor/Theme.h"
#include "editor/widgets/VectorIcons.h"
#include "services/FontRegistry.h"
#include "services/IconCache.h"

using namespace factory_editor_internal;

void FactoryNodeEditor::drawNodePropertiesSection(uint64_t nodeId) {
    const Node* node = m_graph->getNode(nodeId);
    if (!node) {
        ImGui::TextDisabled("Node not found.");
        return;
    }

    const auto& gameData = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const Machine* mach = gameData.findMachine(node->machine_key);
    const Recipe* rec = gameData.findRecipe(node->selected_recipe_key);
    const gamedata::NodeEval* nodeEval = m_graph->getNodeEval(nodeId);
    const gamedata::NodeMetricsResult* nodeMetrics = m_solver->getNodeMetrics(nodeId);

    ImGui::PushID("##props_node");

    // Virtual Resource Source (Import) / Sink (Export) Inspector branch (ADD-10)
    if (node->isVirtualTerminal()) {
        const bool isSource = (node->kind == NodeKind::ResourceSource);
        const Resource* res = gameData.findResource(node->virtual_resource_key);
        const float headerIconSize = std::max(24.0f, ImGui::GetFontSize() * 1.45f);
        if (res) {
            ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                         ImVec2(headerIconSize, headerIconSize));
            ImGui::SameLine();
        }

        const float muteBtnSize = std::max(20.0f, ImGui::GetFrameHeight());
        const float headerTextWidth = std::max(60.0f, ImGui::GetContentRegionAvail().x - muteBtnSize - ImGui::GetStyle().ItemSpacing.x);
        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + headerTextWidth);
        ImGui::TextUnformatted(node->name.c_str());
        ImGui::PopTextWrapPos();
        drawStatusPill(isSource ? "IMPORT" : "EXPORT",
                       isSource ? pal.terminalSourceAccent : pal.terminalSinkAccent);
        ImGui::SameLine(0.0f, 4.0f);
        const std::optional<uint64_t> termMutingAnc =
            (node->subgraph_id != kRootSubgraphId)
                ? m_graph->getEffectiveMutingAncestor(node->subgraph_id)
                : std::nullopt;
        if (node->muted) {
            drawStatusPill("MUTED", pal.statusMuted);
        } else if (termMutingAnc.has_value()) {
            drawStatusPill("MUTED (PARENT)", pal.statusMuted);
        } else if (node->is_unresolved) {
            drawStatusPill("UNRESOLVED", pal.statusError);
        } else {
            drawStatusPill("OK", pal.statusOk);
        }
        ImGui::EndGroup();

        ImGui::SameLine();
        const float rightX = ImGui::GetWindowContentRegionMax().x - muteBtnSize;
        if (rightX > ImGui::GetCursorPosX()) {
            ImGui::SetCursorPosX(rightX);
        }
        if (ui_icons::muteToggleButton(
                "##term_header_mute_btn", node->muted, muteBtnSize,
                ImGui::GetColorU32(pal.statusWarning), ImGui::GetColorU32(pal.textMuted))) {
            executeCommand(std::make_unique<ToggleNodeMutedCommand>(node->id, node->muted, !node->muted));
            node = m_graph->getNode(nodeId);
            if (!node) {
                ImGui::PopID();
                return;
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(node->muted ? "Unmute Terminal (M)" : "Mute Terminal (M)");
        }

        ImGui::Separator();

        ImGui::TextDisabled("Type:");
        ImGui::SameLine();
        ImGui::TextUnformatted(isSource ? "Resource Import (Virtual Source)" : "Resource Export (Virtual Sink)");

        ImGui::TextDisabled("Resource:");
        ImGui::SameLine();
        ImGui::TextUnformatted(res ? res->name.c_str() : node->virtual_resource_key.c_str());

        bool mutedVal = node->muted;
        if (ImGui::Checkbox("Muted (M)##term_muted", &mutedVal) && mutedVal != node->muted) {
            executeCommand(std::make_unique<ToggleNodeMutedCommand>(node->id, node->muted, mutedVal));
            node = m_graph->getNode(nodeId);
            if (!node) {
                ImGui::PopID();
                return;
            }
        }
        if (const auto mutingAnc = (node->subgraph_id != kRootSubgraphId)
                ? m_graph->getEffectiveMutingAncestor(node->subgraph_id)
                : std::nullopt;
            mutingAnc.has_value()) {
            const Subgraph* ancSg = m_graph->getSubgraph(*mutingAnc);
            const std::string ancName = (ancSg && !ancSg->name.empty())
                ? ancSg->name
                : ("Subgraph " + std::to_string(*mutingAnc));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(pal.statusMuted, "Effectively muted by parent subgraph '%s'", ancName.c_str());
            ImGui::PopTextWrapPos();
            std::string goLbl = "Go to '" + ancName + "'##term_go_muting_anc";
            if (ImGui::SmallButton(goLbl.c_str())) {
                focusSubgraph(*mutingAnc, /*zoomToFit=*/false);
            }
        }

        if (node->subgraph_id != kRootSubgraphId) {
            bool localOnlyVal = node->local_only;
            if (ImGui::Checkbox("Local only (hide from subgraph card)##term_local_only", &localOnlyVal) &&
                localOnlyVal != node->local_only) {
                executeCommand(std::make_unique<SetNodeLocalOnlyCommand>(node->id, node->local_only, localOnlyVal));
                node = m_graph->getNode(nodeId);
                if (!node) {
                    ImGui::PopID();
                    return;
                }
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "When unchecked, connected virtual terminals appear as replaceable input/output stub pins\n"
                    "on parent Subgraph Cards. Check to keep strictly internal (e.g. local water or byproduct void).");
            }
            if (const Subgraph* curSg = m_graph->getSubgraph(node->subgraph_id)) {
                if (ImGui::SmallButton("Move to Parent (External Portal)##term_move_parent")) {
                    const uint64_t parentTarget = curSg->parent_id;
                    moveItemsToSubgraph(parentTarget, {node->id}, {});
                    ImGui::PopID();
                    return;
                }
            }
        }

        if (node->is_unresolved) {
            ImGui::Spacing();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(pal.statusError,
                               "Unresolved resource key '%s' (not found in loaded game data).",
                               node->virtual_resource_key.c_str());
            ImGui::PopTextWrapPos();
        }

        const auto& portIds = isSource ? node->output_ports : node->input_ports;
        const uint64_t termPortId = portIds.empty() ? static_cast<uint64_t>(-1) : portIds.front();
        Port* port = (termPortId == static_cast<uint64_t>(-1)) ? nullptr : m_graph->getPort(termPortId);
        if (port) {
            ImGui::Spacing();
            const std::string rateSuffix = m_graph->formatResourceRateSuffix(port->resource_key);
            if (rateSuffix.empty()) {
                ImGui::TextDisabled("Rate Constraint:");
            } else {
                ImGui::TextDisabled("Rate Constraint (%s):", rateSuffix.c_str());
            }

            const std::string editExpr = m_graph->getPortConstraintEditExpr(port->id);
            const auto siSpec = resourceSiUnitSpec(gameData, port->resource_key);
            MathInputConfig mcfg;
            mcfg.label = "##inspector_term_rate";
            mcfg.width = -FLT_MIN;
            mcfg.stored_formula = port->constraint_expr;
            mcfg.edit_formula = editExpr;
            mcfg.display_value_text = (port->user_constraint >= 0.0)
                ? formatResourceValueWithUnit(*m_graph, port->resource_key, port->user_constraint)
                : std::string{};
            mcfg.stored_error = port->constraint_expr_error;
            mcfg.placeholder = isSource ? "Unlimited Supply" : "Passive Sink";
            mcfg.preview_unit_suffix = rateSuffix;
            mcfg.eval_options.si_unit = siSpec;
            mcfg.eval_options.allow_negative = false;
            mcfg.display_precision = m_graph->getDisplayPrecision();
            mcfg.allow_empty = true;
            mcfg.show_inline_preview = true;

            MathInputResult mres = drawMathInput(m_inspectorMachineMathSession, mcfg);
            if (mres.hovered && !mres.tooltip_addition.empty()) {
                ImGui::SetTooltip("%s", mres.tooltip_addition.c_str());
            }
            if (mres.committed && mres.valid && mres.current_text != editExpr) {
                executeCommand(std::make_unique<SetPortConstraintCommand>(
                    port->id, port->constraint_expr, port->constraint_expr_unit,
                    mres.current_text, m_graph->getRateUnit()));
                node = m_graph->getNode(nodeId);
                port = m_graph->getPort(termPortId);
                if (!node || !port) {
                    ImGui::PopID();
                    return;
                }
            }

            const ConstraintMode resolvedMode = m_solver->getResolvedConstraintMode(port->id);
            const std::string autoLbl = (resolvedMode != ConstraintMode::AUTO)
                ? (std::string("Auto (") + constraintModeToString(resolvedMode) + ")")
                : "Auto";
            const std::string modePreview = (port->constraint_mode == ConstraintMode::AUTO)
                ? autoLbl
                : constraintModeToString(port->constraint_mode);
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##inspector_term_mode", modePreview.c_str())) {
                bool termModeChanged = false;
                auto modeItem = [&](const char* lbl, ConstraintMode mode) {
                    if (!port) return;
                    const bool sel = (port->constraint_mode == mode);
                    if (ImGui::Selectable(lbl, sel) && !sel) {
                        executeCommand(std::make_unique<SetPortConstraintModeCommand>(
                            port->id, port->constraint_mode, mode));
                        termModeChanged = true;
                        port = m_graph->getPort(termPortId);
                    }
                    if (sel) ImGui::SetItemDefaultFocus();
                };
                modeItem(autoLbl.c_str(), ConstraintMode::AUTO);
                modeItem("Limit (Cap)", ConstraintMode::LIMIT);
                modeItem("Target (Pull)", ConstraintMode::TARGET);
                modeItem("Push (Force Downstream)", ConstraintMode::PUSH);
                ImGui::EndCombo();
                if (termModeChanged) {
                    node = m_graph->getNode(nodeId);
                    port = m_graph->getPort(termPortId);
                    if (!node || !port) {
                        ImGui::PopID();
                        return;
                    }
                }
            }

            const bool hasAnyConstraint = !port->constraint_expr.empty() || port->constraint_mode != ConstraintMode::AUTO;
            ImGui::BeginDisabled(!hasAnyConstraint);
            if (ImGui::SmallButton("Clear Constraint##term_clear_btn")) {
                executeCommand(std::make_unique<SetPortConstraintCommand>(
                    port->id, port->constraint_expr, port->constraint_expr_unit,
                    "", m_graph->getRateUnit(), port->constraint_mode, ConstraintMode::AUTO));
                node = m_graph->getNode(nodeId);
                port = m_graph->getPort(termPortId);
                if (!node || !port) {
                    ImGui::PopID();
                    return;
                }
            }
            ImGui::EndDisabled();

            ImGui::Separator();
            const std::string actualStr = formatResourceValueWithUnit(*m_graph, port->resource_key, port->rate);
            ImGui::TextDisabled("Actual Flow:");
            ImGui::SameLine();
            {
                ScopedFont mf(FontRegistry::resolveMathFont());
                ImGui::TextUnformatted(actualStr.c_str());
            }

            const double sat = m_solver->getGoalSaturation(port->id);
            if (sat >= 0.0) {
                {
                    ScopedFont mf(FontRegistry::resolveMathFont());
                    if (m_solver->isGoalBottlenecked(port->id)) {
                        ImGui::TextColored(pal.statusBottleneck,
                                           "Saturation: %.1f%% (Bottlenecked)", sat * 100.0);
                    } else {
                        ImGui::TextColored(pal.statusOk, "Saturation: %.1f%%", sat * 100.0);
                    }
                }
                if (m_solver->isGoalBottlenecked(port->id)) {
                    const auto& causes = m_solver->getPortBottleneckCauses(port->id);
                    const std::string causeSummary = formatBottleneckCausesSummary(*m_graph, causes);
                    if (!causeSummary.empty()) {
                        ImGui::PushTextWrapPos(0.0f);
                        ImGui::TextColored(pal.glyphLimitActive, "%s", causeSummary.c_str());
                        ImGui::PopTextWrapPos();
                    }
                    uint64_t primaryCauseNode = static_cast<uint64_t>(-1);
                    for (const auto& c : causes) {
                        if (c.node_id != static_cast<uint64_t>(-1)) {
                            primaryCauseNode = c.node_id;
                            break;
                        }
                    }
                    if (primaryCauseNode != static_cast<uint64_t>(-1) &&
                        ImGui::SmallButton("Go to Cause##term_insp_cause")) {
                        focusNode(primaryCauseNode, /*zoomToFit=*/false);
                    }
                }
            }
        }

        ImGui::PopID();
        return;
    }

    // 1. Header: Dynamic machine icon + node name + status pill + quick Mute toggle
    const float headerIconSize = std::max(24.0f, ImGui::GetFontSize() * 1.45f);
    if (mach) {
        const std::string variantId = resolveNodeMachineVariantIconId(*m_graph, *node);
        ImTextureID icon = variantId.empty()
            ? IconCache::instance().getMachineIcon(m_iconPackageId, *mach)
            : IconCache::instance().getMachineIcon(m_iconPackageId, *mach, variantId);
        ImGui::Image(icon, ImVec2(headerIconSize, headerIconSize));
        ImGui::SameLine();
    }

    const float muteBtnSize = std::max(20.0f, ImGui::GetFrameHeight());
    const float headerTextWidth = std::max(60.0f, ImGui::GetContentRegionAvail().x - muteBtnSize - ImGui::GetStyle().ItemSpacing.x);
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + headerTextWidth);
    ImGui::TextUnformatted(node->name.c_str());
    ImGui::PopTextWrapPos();

    gamedata::EvalStatus evalStatus = nodeEval ? nodeEval->status : gamedata::EvalStatus::OK;
    if (node->is_unresolved) evalStatus = gamedata::EvalStatus::ERROR;
    const std::optional<uint64_t> nodeMutingAnc =
        (node->subgraph_id != kRootSubgraphId)
            ? m_graph->getEffectiveMutingAncestor(node->subgraph_id)
            : std::nullopt;
    if (node->muted) {
        drawStatusPill("MUTED", pal.statusMuted);
    } else if (nodeMutingAnc.has_value()) {
        drawStatusPill("MUTED (PARENT)", pal.statusMuted);
    } else if (node->is_unresolved) {
        drawStatusPill("UNRESOLVED", pal.statusError);
    } else if (evalStatus != gamedata::EvalStatus::OK) {
        drawStatusPill(evalStatusLabel(evalStatus), evalStatusColor(evalStatus));
    } else {
        drawStatusPill("OK", pal.statusOk);
    }
    ImGui::EndGroup();

    ImGui::SameLine();
    const float rightX = ImGui::GetWindowContentRegionMax().x - muteBtnSize;
    if (rightX > ImGui::GetCursorPosX()) {
        ImGui::SetCursorPosX(rightX);
    }
    if (ui_icons::muteToggleButton(
            "##header_mute_btn",
            node->muted,
            muteBtnSize,
            ImGui::GetColorU32(pal.statusWarning),
            ImGui::GetColorU32(pal.textMuted))) {
        executeCommand(std::make_unique<ToggleNodeMutedCommand>(node->id, node->muted, !node->muted));
        node = m_graph->getNode(nodeId);
        if (!node) {
            ImGui::PopID();
            return;
        }
        nodeEval = m_graph->getNodeEval(nodeId);
        nodeMetrics = m_solver->getNodeMetrics(nodeId);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(node->muted ? "Unmute Node (M)" : "Mute Node (M)");
    }

    ImGui::Separator();

    // 2. Recipe Row (plus Replace Recipe action, Decision M6)
    if (node->is_unresolved) {
        ImGui::PushStyleColor(ImGuiCol_Text, pal.statusError);
        if (!node->selected_recipe_key.empty()) {
            ImGui::TextWrapped("Missing recipe: %s", node->selected_recipe_key.c_str());
        }
        if (!node->machine_key.empty() && !gameData.findMachine(node->machine_key)) {
            ImGui::TextWrapped("Missing machine: %s", node->machine_key.c_str());
        }
        ImGui::PopStyleColor();
        if (ImGui::Button("Replace Recipe...##insp_replace_unresolved", ImVec2(-FLT_MIN, 0.0f))) {
            openReplaceRecipePicker(node->id);
        }
        ImGui::Spacing();
    } else if (rec) {
        ImGui::TextDisabled("Recipe:");
        ImGui::SameLine();
        ImGui::TextUnformatted(rec->name.empty() ? rec->id.c_str() : rec->name.c_str());
        const double craftTime = (nodeEval && nodeEval->craft_time_s > 0.0)
            ? nodeEval->craft_time_s
            : rec->time_seconds;
        if (craftTime > 0.0) {
            ImGui::SameLine();
            ScopedFont mf(FontRegistry::resolveMathFont());
            const std::string timeStr = "(" + numfmt::formatNumber(craftTime, m_graph->getDisplayPrecision()) + "s)";
            ImGui::TextDisabled("%s", timeStr.c_str());
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Replace...##insp_replace_recipe")) {
            openReplaceRecipePicker(node->id);
        }
    }

    // 3. Machine Row (clipped selector + vector star preferred toggle)
    ImGui::TextDisabled("Machine:");
    drawMachineSelectorRow(*node, 0.0f, "##pref_machine_insp");
    node = m_graph->getNode(nodeId);
    if (!node) {
        ImGui::PopID();
        return;
    }
    nodeEval = m_graph->getNodeEval(nodeId);
    nodeMetrics = m_solver->getNodeMetrics(nodeId);

    ImGui::Spacing();

    // 4. Machine Count & Constraint Row
    const std::string countStr = numfmt::formatNumber(node->machine_count, m_graph->getDisplayPrecision());
    ImGui::TextDisabled("Count:");
    ImGui::SameLine();
    {
        ScopedFont mf(FontRegistry::resolveMathFont());
        ImGui::TextUnformatted(countStr.c_str());
    }

    bool mutedVal = node->muted;
    if (ImGui::Checkbox("Muted (M)##node_muted", &mutedVal) && mutedVal != node->muted) {
        executeCommand(std::make_unique<ToggleNodeMutedCommand>(node->id, node->muted, mutedVal));
        node = m_graph->getNode(nodeId);
        if (!node) {
            ImGui::PopID();
            return;
        }
        nodeEval = m_graph->getNodeEval(nodeId);
        nodeMetrics = m_solver->getNodeMetrics(nodeId);
    }
    if (const auto mutingAnc = (node->subgraph_id != kRootSubgraphId)
            ? m_graph->getEffectiveMutingAncestor(node->subgraph_id)
            : std::nullopt;
        mutingAnc.has_value()) {
        const Subgraph* ancSg = m_graph->getSubgraph(*mutingAnc);
        const std::string ancName = (ancSg && !ancSg->name.empty())
            ? ancSg->name
            : ("Subgraph " + std::to_string(*mutingAnc));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(pal.statusMuted, "Effectively muted by parent subgraph '%s'", ancName.c_str());
        ImGui::PopTextWrapPos();
        std::string goLbl = "Go to '" + ancName + "'##node_go_muting_anc";
        if (ImGui::SmallButton(goLbl.c_str())) {
            focusSubgraph(*mutingAnc, /*zoomToFit=*/false);
        }
    }

    ImGui::TextDisabled("Machine Constraint:");
    {
        MathInputConfig mcfg;
        mcfg.label = "##inspector_machine_constraint";
        mcfg.width = -FLT_MIN;
        mcfg.stored_formula = node->machine_constraint_expr;
        mcfg.edit_formula = node->machine_constraint_expr;
        mcfg.display_value_text = (node->machine_constraint >= 0.0)
            ? numfmt::formatNumber(node->machine_constraint, m_graph->getDisplayPrecision())
            : std::string{};
        mcfg.stored_error = node->machine_constraint_error;
        mcfg.placeholder = "Unlimited";
        mcfg.eval_options.allow_negative = false;
        mcfg.display_precision = m_graph->getDisplayPrecision();
        mcfg.allow_empty = true;
        mcfg.show_inline_preview = true;

        MathInputResult mres = drawMathInput(m_inspectorMachineMathSession, mcfg);
        if (mres.hovered && !mres.tooltip_addition.empty()) {
            ImGui::SetTooltip("%s", mres.tooltip_addition.c_str());
        }
        if (mres.committed && mres.valid && mres.current_text != node->machine_constraint_expr) {
            executeCommand(std::make_unique<SetNodeMachineConstraintCommand>(
                node->id, node->machine_constraint_expr, mres.current_text));
            node = m_graph->getNode(nodeId);
            if (!node) {
                ImGui::PopID();
                return;
            }
            nodeEval = m_graph->getNodeEval(nodeId);
            nodeMetrics = m_solver->getNodeMetrics(nodeId);
        }

        const ConstraintMode resolvedMode = m_solver->getResolvedNodeConstraintMode(node->id);
        std::string modePreview;
        if (node->machine_constraint_mode == ConstraintMode::AUTO) {
            modePreview = (resolvedMode != ConstraintMode::AUTO)
                ? (std::string("Auto (") + constraintModeToString(resolvedMode) + ")")
                : "Auto";
        } else {
            modePreview = constraintModeToString(node->machine_constraint_mode);
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##inspector_machine_mode", modePreview.c_str())) {
            const std::string autoLbl = (resolvedMode != ConstraintMode::AUTO)
                ? (std::string("Auto (") + constraintModeToString(resolvedMode) + ")")
                : "Auto";
            bool modeChanged = false;
            auto modeItem = [&](const char* lbl, ConstraintMode mode, bool disabled) {
                if (!node) return;
                const bool sel = (node->machine_constraint_mode == mode);
                ImGui::BeginDisabled(disabled);
                if (ImGui::Selectable(lbl, sel) && !sel) {
                    executeCommand(std::make_unique<SetNodeMachineConstraintCommand>(
                        node->id, node->machine_constraint_expr, node->machine_constraint_expr,
                        node->machine_constraint_mode, mode));
                    modeChanged = true;
                    node = m_graph->getNode(nodeId);
                }
                ImGui::EndDisabled();
                if (disabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("Push requires a numeric machine count (>= 0)");
                }
                if (sel) ImGui::SetItemDefaultFocus();
            };
            modeItem(autoLbl.c_str(), ConstraintMode::AUTO, false);
            modeItem("Limit (Cap)", ConstraintMode::LIMIT, false);
            modeItem("Target (Pull)", ConstraintMode::TARGET, false);
            modeItem("Push (Force Downstream)", ConstraintMode::PUSH, !node || node->machine_constraint < 0.0);
            ImGui::EndCombo();
            if (modeChanged) {
                node = m_graph->getNode(nodeId);
                if (!node) {
                    ImGui::PopID();
                    return;
                }
                nodeEval = m_graph->getNodeEval(nodeId);
                nodeMetrics = m_solver->getNodeMetrics(nodeId);
            }
        }
        const double sat = m_solver->getNodeGoalSaturation(node->id);
        if (sat >= 0.0) {
            {
                ScopedFont mf(FontRegistry::resolveMathFont());
                if (m_solver->isNodeGoalBottlenecked(node->id)) {
                    ImGui::TextColored(pal.statusBottleneck,
                                       "Saturation: %.1f%% (Bottlenecked)", sat * 100.0);
                } else {
                    ImGui::TextColored(pal.statusOk,
                                       "Saturation: %.1f%%", sat * 100.0);
                }
            }
            if (m_solver->isNodeGoalBottlenecked(node->id)) {
                const auto& causes = m_solver->getNodeBottleneckCauses(node->id);
                const std::string causeSummary = formatBottleneckCausesSummary(*m_graph, causes);
                if (!causeSummary.empty()) {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(pal.glyphLimitActive, "%s", causeSummary.c_str());
                    ImGui::PopTextWrapPos();
                }
                uint64_t primaryCauseNode = static_cast<uint64_t>(-1);
                for (const auto& c : causes) {
                    if (c.node_id != static_cast<uint64_t>(-1)) {
                        primaryCauseNode = c.node_id;
                        break;
                    }
                }
                if (primaryCauseNode != static_cast<uint64_t>(-1) &&
                    ImGui::SmallButton("Go to Cause##node_insp_cause")) {
                    focusNode(primaryCauseNode, /*zoomToFit=*/false);
                }
            }
        }
    }

    // 5. Diagnostics & Setup
    if (nodeEval && !nodeEval->messages.empty()) {
        ImGui::Spacing();
        for (const auto& msg : nodeEval->messages) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(evalStatusColor(msg.severity), "%s: %s",
                               evalStatusLabel(msg.severity), msg.text.c_str());
            ImGui::PopTextWrapPos();
        }
    }
    if (nodeMetrics && !nodeMetrics->messages.empty()) {
        for (const auto& msg : nodeMetrics->messages) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(evalStatusColor(msg.severity), "%s: %s",
                               evalStatusLabel(msg.severity), msg.text.c_str());
            ImGui::PopTextWrapPos();
        }
    }

    if (rec && !rec->setup.empty()) {
        ImGui::Spacing();
        ImGui::TextDisabled("Setup");
        ImGui::Separator();
        const float setupIconSize = ImGui::GetFontSize();
        for (const auto& item : rec->setup) {
            if (const Resource* res = gameData.findResource(item.resource)) {
                ImTextureID resIcon = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                ImGui::Image(resIcon, ImVec2(setupIconSize, setupIconSize));
                ImGui::SameLine();
            }
            ImGui::TextUnformatted(getResourceDisplayName(gameData, item.resource).c_str());
            ImGui::SameLine();
            {
                ScopedFont mf(FontRegistry::resolveMathFont());
                const std::string qtyStr = "x" + formatDoubleScalar("%.4g", item.amount);
                ImGui::TextDisabled("%s", qtyStr.c_str());
            }
        }
    }

    // 6. Parameters
    ImGui::Spacing();
    drawNodeParameters(nodeId, /*onlyBodyPlacement=*/false, /*inNodeBody=*/false, -FLT_MIN, nullptr);

    // Parameter edits inside drawNodeParameters can re-evaluate and re-solve, invalidating cached pointers.
    node = m_graph->getNode(nodeId);
    nodeEval = m_graph->getNodeEval(nodeId);
    nodeMetrics = m_solver->getNodeMetrics(nodeId);
    evalStatus = nodeEval ? nodeEval->status : gamedata::EvalStatus::OK;
    if (node && node->is_unresolved) evalStatus = gamedata::EvalStatus::ERROR;

    // 7. Node Metrics (tabular right-aligned)
    if (node && nodeMetrics && !node->muted &&
        evalStatus != gamedata::EvalStatus::BLOCKED && evalStatus != gamedata::EvalStatus::ERROR) {
        std::vector<std::pair<const gamedata::MetricDef*, const gamedata::EvaluatedNodeMetric*>> activeMetrics;
        for (const auto& mdef : gameData.metrics) {
            const auto* nm = nodeMetrics->findMetric(mdef.id);
            if (nm && nm->enabled) {
                activeMetrics.emplace_back(&mdef, nm);
            }
        }
        if (!activeMetrics.empty()) {
            ImGui::Spacing();
            ImGui::TextDisabled("Node Metrics");
            ImGui::Separator();
            if (ImGui::BeginTable("##node_metrics_table", 2,
                                  ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn("Metric", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed);
                for (const auto& [mdef, nm] : activeMetrics) {
                    const std::string mLabel = mdef->label.empty() ? mdef->id : mdef->label;
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(mLabel.c_str());
                    ImGui::TableNextColumn();
                    if (nm->status == gamedata::EvalStatus::ERROR) {
                        ImGui::TextColored(pal.statusError, "Error");
                        if (!nm->error_message.empty() && ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("%s", nm->error_message.c_str());
                        }
                    } else {
                        const std::string valStr = formatMetricValueString(*mdef, nm->value, *m_graph);
                        ScopedFont mf(FontRegistry::resolveMathFont());
                        const float availW = ImGui::GetContentRegionAvail().x;
                        const float textW = ImGui::CalcTextSize(valStr.c_str()).x;
                        if (textW < availW) {
                            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availW - textW));
                        }
                        ImGui::TextUnformatted(valStr.c_str());
                    }
                }
                ImGui::EndTable();
            }
        }
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawBulkEditControls(
    const SharedInspectorData& shared,
    const char* idPrefix,
    bool showInnerMuteToggle) {
    const auto& gameData = m_graph->getGameData();
    const float fontSize = ImGui::GetFontSize();

    ImGui::PushID(idPrefix);

    if (shared.valid_node_ids.empty()) {
        ImGui::TextDisabled("No recipe nodes to bulk-edit.");
        ImGui::PopID();
        return;
    }

    // Snapshot IDs because executing a command can invalidate cached SharedInspectorData references.
    const std::vector<uint64_t> targetIds = shared.valid_node_ids;

    if (showInnerMuteToggle) {
        bool anyInnerUnmuted = false;
        for (uint64_t nid : targetIds) {
            if (const Node* n = m_graph->getNode(nid); n && !n->muted) {
                anyInnerUnmuted = true;
                break;
            }
        }
        const char* muteBtnLabel = anyInnerUnmuted
            ? "Mute All Inner Nodes##inner_bulk_mute"
            : "Unmute All Inner Nodes##inner_bulk_mute";
        if (ImGui::SmallButton(muteBtnLabel)) {
            const bool targetMuted = anyInnerUnmuted;
            auto cmd = std::make_unique<CompositeCommand>(
                targetMuted ? "Mute Inner Nodes" : "Unmute Inner Nodes",
                CommandFlags{true, false});
            for (uint64_t nid : targetIds) {
                if (const Node* n = m_graph->getNode(nid); n && n->muted != targetMuted) {
                    cmd->addCommand(std::make_unique<ToggleNodeMutedCommand>(nid, n->muted, targetMuted));
                }
            }
            if (!cmd->isEmpty()) {
                executeCommand(std::move(cmd));
            }
            ImGui::PopID();
            return;
        }
        ImGui::Spacing();
    }

    // 1. Common Machine Selector (when all target nodes share >= 1 compatible visible machine)
    if (shared.common_machines.size() > 1 ||
        (!shared.common_machines.empty() && !shared.machine_is_uniform)) {
        ImGui::TextDisabled("Machine (Shared):");
        std::string preview = "<Mixed>";
        if (shared.machine_is_uniform) {
            if (const Machine* mach = gameData.findMachine(shared.uniform_machine_key)) {
                preview = mach->name;
            } else {
                preview = shared.uniform_machine_key;
            }
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##bulk_machine_selector", preview.c_str())) {
            std::vector<const Machine*> machines;
            machines.reserve(shared.common_machines.size());
            int selectedIdx = -1;
            for (const std::string& mKey : shared.common_machines) {
                const Machine* mach = gameData.findMachine(mKey);
                if (!mach) continue;
                if (shared.machine_is_uniform && shared.uniform_machine_key == mKey) {
                    selectedIdx = static_cast<int>(machines.size());
                }
                machines.push_back(mach);
            }

            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(machines.size()));
            if (selectedIdx >= 0) {
                clipper.IncludeItemByIndex(selectedIdx);
            }
            bool machineChanged = false;
            while (clipper.Step() && !machineChanged) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const Machine& mach = *machines[static_cast<size_t>(i)];
                    const bool isSel = shared.machine_is_uniform && (shared.uniform_machine_key == mach.id);
                    ImGui::PushID(mach.id.c_str());
                    ImGui::Image(
                        IconCache::instance().getMachineIcon(m_iconPackageId, mach),
                        ImVec2(fontSize, fontSize));
                    ImGui::SameLine();
                    if (ImGui::Selectable(mach.name.c_str(), isSel)) {
                        if (auto cmd = buildBulkChangeMachineCommand(*m_graph, targetIds, mach.id)) {
                            executeCommand(std::move(cmd));
                            machineChanged = true;
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Speed: %.2fx", mach.speed);
                    }
                    if (isSel) ImGui::SetItemDefaultFocus();
                    ImGui::PopID();
                    if (machineChanged) break;
                }
            }
            ImGui::EndCombo();
            if (machineChanged) {
                ImGui::PopID();
                return;
            }
        }
        ImGui::Spacing();
    }

    // 2. Shared Parameters (grouped by ui.group)
    if (shared.shared_params.empty()) {
        ImGui::TextDisabled("No shared editable parameters across nodes.");
    } else {
        ImGui::PushID("##bulk_params");
        std::vector<std::string> groupOrder;
        std::unordered_map<std::string, std::vector<size_t>> grouped;
        for (size_t i = 0; i < shared.shared_params.size(); ++i) {
            const std::string& grp = shared.shared_params[i].def->ui.group;
            if (!grouped.contains(grp)) {
                groupOrder.push_back(grp);
            }
            grouped[grp].push_back(i);
        }

        bool executedBulkEdit = false;

        for (size_t gi = 0; gi < groupOrder.size() && !executedBulkEdit; ++gi) {
            const std::string& grp = groupOrder[gi];
            if (!grp.empty()) {
                if (gi > 0) ImGui::Spacing();
                ImGui::TextDisabled("%s", grp.c_str());
                ImGui::Separator();
            }
            for (size_t idx : grouped[grp]) {
                if (executedBulkEdit) break;
                const SharedParamInfo& sp = shared.shared_params[idx];
                const gamedata::ParameterDef& pdef = *sp.def;
                const std::string baseLabel = pdef.label.empty() ? pdef.id : pdef.label;
                const std::string fullLabel = pdef.unit.empty() ? baseLabel : (baseLabel + " (" + pdef.unit + ")");

                ImGui::PushID(pdef.id.c_str());
                switch (pdef.type) {
                    case gamedata::ParameterType::Number:
                    case gamedata::ParameterType::Int: {
                        const bool isInt = (pdef.type == gamedata::ParameterType::Int);
                        ImGui::TextUnformatted(fullLabel.c_str());
                        MathInputConfig mcfg;
                        mcfg.label = "##bulk_val";
                        mcfg.width = -FLT_MIN;
                        if (sp.is_uniform && sp.uniform_value.isNumber()) {
                            const double v = sp.uniform_value.asNumber();
                            mcfg.stored_formula = sp.has_uniform_formula
                                ? sp.uniform_formula
                                : expr::formatNumberAsFormula(v, isInt);
                            mcfg.edit_formula = mcfg.stored_formula;
                            mcfg.display_value_text = isInt
                                ? std::to_string(std::llround(v))
                                : numfmt::formatNumber(v, m_graph->getDisplayPrecision());
                        } else {
                            mcfg.placeholder = "<Mixed>";
                        }
                        mcfg.eval_options.integer_mode = isInt;
                        mcfg.eval_options.allow_negative = !sp.has_min || (sp.min_val < 0.0);
                        mcfg.eval_options.min_value = sp.has_min ? std::optional<double>(sp.min_val) : std::nullopt;
                        mcfg.eval_options.max_value = sp.has_max ? std::optional<double>(sp.max_val) : std::nullopt;
                        mcfg.display_precision = m_graph->getDisplayPrecision();
                        mcfg.preview_unit_suffix = pdef.unit;
                        mcfg.allow_empty = false;
                        mcfg.show_inline_preview = true;

                        MathInputResult mres = drawMathInput(m_bulkParamMathSession, mcfg);
                        if (mres.hovered && !mres.tooltip_addition.empty()) {
                            ImGui::SetTooltip("%s", mres.tooltip_addition.c_str());
                        }
                        if (mres.committed && mres.valid && !mres.is_empty) {
                            if (auto cmd = buildBulkChangeParamFormulaCommand(
                                    *m_graph, targetIds, pdef.id, mres.current_text)) {
                                executeCommand(std::move(cmd));
                                executedBulkEdit = true;
                            }
                        }
                        break;
                    }
                    case gamedata::ParameterType::Bool: {
                        bool val = sp.is_uniform && sp.uniform_value.isBool() && sp.uniform_value.asBool();
                        if (!sp.is_uniform) {
                            ImGui::PushItemFlag(ImGuiItemFlags_MixedValue, true);
                        }
                        const bool toggled = ImGui::Checkbox(fullLabel.c_str(), &val);
                        if (!sp.is_uniform) {
                            ImGui::PopItemFlag();
                        }
                        if (toggled) {
                            const bool targetBool = sp.is_uniform ? val : true;
                            if (auto cmd = buildBulkChangeParamCommand(
                                    *m_graph, targetIds, pdef.id, gamedata::ParamValue::boolean(targetBool))) {
                                executeCommand(std::move(cmd));
                                executedBulkEdit = true;
                            }
                        }
                        break;
                    }
                    case gamedata::ParameterType::Enum: {
                        const gamedata::OptionSet* os = gameData.findOptionSet(pdef.option_set);
                        std::string preview = "<Mixed>";
                        if (sp.is_uniform && sp.uniform_value.isString()) {
                            preview = getOptionDisplayLabel(os, sp.uniform_value.asString());
                        }
                        ImGui::TextUnformatted(fullLabel.c_str());
                        ImGui::SetNextItemWidth(-FLT_MIN);
                        if (ImGui::BeginCombo("##bulk_val", preview.c_str())) {
                            ImGuiListClipper clipper;
                            clipper.Begin(static_cast<int>(sp.allowed_options.size()));
                            while (clipper.Step()) {
                                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                                    const std::string& optKey = sp.allowed_options[static_cast<size_t>(i)];
                                    const std::string optLbl = getOptionDisplayLabel(os, optKey);
                                    const bool sel = sp.is_uniform && sp.uniform_value.isString() &&
                                                     sp.uniform_value.asString() == optKey;
                                    ImGui::PushID(optKey.c_str());
                                    if (ImTextureID optIcon = IconCache::instance().getOptionIconIfReady(
                                            m_iconPackageId, pdef.option_set, optKey);
                                        optIcon != 0) {
                                        ImGui::Image(optIcon, ImVec2(fontSize, fontSize));
                                        ImGui::SameLine();
                                    } else {
                                        (void)IconCache::instance().getOptionIcon(
                                            m_iconPackageId, pdef.option_set, optKey);
                                    }
                                    if (ImGui::Selectable(optLbl.c_str(), sel)) {
                                        if (auto cmd = buildBulkChangeParamCommand(
                                                *m_graph, targetIds, pdef.id,
                                                gamedata::ParamValue::string(optKey))) {
                                            executeCommand(std::move(cmd));
                                            executedBulkEdit = true;
                                        }
                                    }
                                    if (sel) ImGui::SetItemDefaultFocus();
                                    ImGui::PopID();
                                }
                            }
                            ImGui::EndCombo();
                        }
                        break;
                    }
                    case gamedata::ParameterType::ResourceChoice: {
                        std::string preview = "<Mixed>";
                        if (sp.is_uniform && sp.uniform_value.isString()) {
                            preview = getResourceDisplayName(gameData, sp.uniform_value.asString());
                        }
                        ImGui::TextUnformatted(fullLabel.c_str());
                        ImGui::SetNextItemWidth(-FLT_MIN);
                        if (ImGui::BeginCombo("##bulk_val", preview.c_str())) {
                            ImGuiListClipper clipper;
                            clipper.Begin(static_cast<int>(sp.allowed_resources.size()));
                            while (clipper.Step()) {
                                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                                    const std::string& resId = sp.allowed_resources[static_cast<size_t>(i)];
                                    const std::string resLbl = getResourceDisplayName(gameData, resId);
                                    const bool sel = sp.is_uniform && sp.uniform_value.isString() &&
                                                     sp.uniform_value.asString() == resId;
                                    ImGui::PushID(resId.c_str());
                                    if (const Resource* res = gameData.findResource(resId)) {
                                        ImGui::Image(
                                            IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                                            ImVec2(fontSize, fontSize));
                                        ImGui::SameLine();
                                    }
                                    if (ImGui::Selectable(resLbl.c_str(), sel)) {
                                        if (auto cmd = buildBulkChangeParamCommand(
                                                *m_graph, targetIds, pdef.id,
                                                gamedata::ParamValue::string(resId))) {
                                            executeCommand(std::move(cmd));
                                            executedBulkEdit = true;
                                        }
                                    }
                                    if (sel) ImGui::SetItemDefaultFocus();
                                    ImGui::PopID();
                                }
                            }
                            ImGui::EndCombo();
                        }
                        break;
                    }
                    case gamedata::ParameterType::Slots: {
                        if (sp.common_slot_count > 0) {
                            const gamedata::OptionSet* os = gameData.findOptionSet(pdef.option_set);
                            ImGui::TextUnformatted(fullLabel.c_str());
                            for (int s = 0; s < sp.common_slot_count && !executedBulkEdit; ++s) {
                                ImGui::PushID(s);
                                if (s > 0) ImGui::SameLine();
                                std::string btnLbl = "<Mixed>";
                                if (sp.slot_is_uniform[static_cast<size_t>(s)]) {
                                    const auto& valOpt = sp.slot_uniform_values[static_cast<size_t>(s)];
                                    btnLbl = valOpt.has_value()
                                        ? getOptionDisplayLabel(os, *valOpt)
                                        : "[Empty]";
                                }
                                btnLbl += "##bulk_slot";
                                if (ImGui::SmallButton(btnLbl.c_str())) {
                                    ImGui::OpenPopup("##bulk_slot_picker");
                                }
                                if (ImGui::BeginPopup("##bulk_slot_picker")) {
                                    if (pdef.allow_empty && ImGui::Selectable("[Empty]")) {
                                        if (auto cmd = buildBulkChangeSlotCommand(
                                                *m_graph, targetIds, pdef.id, static_cast<size_t>(s), std::nullopt)) {
                                            executeCommand(std::move(cmd));
                                            executedBulkEdit = true;
                                        }
                                    }
                                    for (const std::string& optKey : sp.allowed_options) {
                                        const std::string optLbl = getOptionDisplayLabel(os, optKey);
                                        if (ImGui::Selectable(optLbl.c_str())) {
                                            if (auto cmd = buildBulkChangeSlotCommand(
                                                    *m_graph, targetIds, pdef.id, static_cast<size_t>(s), optKey)) {
                                                executeCommand(std::move(cmd));
                                                executedBulkEdit = true;
                                            }
                                        }
                                    }
                                    ImGui::EndPopup();
                                }
                                ImGui::PopID();
                            }
                        }
                        break;
                    }
                }
                ImGui::PopID();
            }
        }
        ImGui::PopID();
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawSubgraphInspectorSection(uint64_t subgraphId) {
    const Subgraph* sg = m_graph->getSubgraph(subgraphId);
    if (!sg) {
        ImGui::TextDisabled("Subgraph not found.");
        return;
    }

    ensureCanvasViewFresh();
    const SubgraphCardView* card = findCachedSubgraphCardView(subgraphId);
    const auto& gameData = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const float fontSize = ImGui::GetFontSize();

    ImGui::PushID("##props_subgraph");

    // 1. Header: Resolved Icon + Editable Name + Status Pill + Quick Mute Toggle
    const float headerIconSize = std::max(24.0f, fontSize * 1.45f);
    const ImVec4 accentCol = theme::resolveSubgraphAccentColor(pal, sg->accent_color);
    bool drewTextureIcon = false;
    if (card && card->resolved_icon_kind == SubgraphIconKind::Resource && !card->resolved_icon_id.empty()) {
        if (const Resource* res = gameData.findResource(card->resolved_icon_id)) {
            ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                         ImVec2(headerIconSize, headerIconSize));
            drewTextureIcon = true;
        }
    } else if (card && card->resolved_icon_kind == SubgraphIconKind::Machine && !card->resolved_icon_id.empty()) {
        if (const Machine* mach = gameData.findMachine(card->resolved_icon_id)) {
            ImGui::Image(IconCache::instance().getMachineIcon(m_iconPackageId, *mach),
                         ImVec2(headerIconSize, headerIconSize));
            drewTextureIcon = true;
        }
    }
    if (!drewTextureIcon) {
        const ImVec2 iconPos = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(headerIconSize, headerIconSize));
        ui_icons::drawSubgraphGlyph(
            ImGui::GetWindowDrawList(),
            ImVec2(iconPos.x + headerIconSize * 0.5f, iconPos.y + headerIconSize * 0.5f),
            headerIconSize * 0.78f,
            ImGui::GetColorU32(accentCol));
    }
    ImGui::SameLine();

    const float muteBtnSize = std::max(20.0f, ImGui::GetFrameHeight());
    const float nameInputW = std::max(80.0f, ImGui::GetContentRegionAvail().x - muteBtnSize - ImGui::GetStyle().ItemSpacing.x);

    if (m_inspectedSubgraphNameId != sg->id) {
        m_inspectedSubgraphNameId = sg->id;
        std::snprintf(m_inspectedSubgraphNameBuf, sizeof(m_inspectedSubgraphNameBuf), "%s", sg->name.c_str());
    }

    ImGui::BeginGroup();
    if (m_focusSubgraphNameInputNextFrame) {
        ImGui::SetKeyboardFocusHere();
        m_focusSubgraphNameInputNextFrame = false;
    }
    ImGui::SetNextItemWidth(nameInputW);
    const bool nameEnter = ImGui::InputText(
        "##sg_insp_name",
        m_inspectedSubgraphNameBuf,
        sizeof(m_inspectedSubgraphNameBuf),
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    const bool nameActive = ImGui::IsItemActive();
    const bool nameDeactivated = ImGui::IsItemDeactivatedAfterEdit();
    if (!nameActive && !nameEnter && !nameDeactivated && sg->name != m_inspectedSubgraphNameBuf) {
        std::snprintf(m_inspectedSubgraphNameBuf, sizeof(m_inspectedSubgraphNameBuf), "%s", sg->name.c_str());
    }
    if (nameEnter || nameDeactivated) {
        std::string trimmed(m_inspectedSubgraphNameBuf);
        const size_t first = trimmed.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            trimmed.clear();
        } else {
            const size_t last = trimmed.find_last_not_of(" \t\r\n");
            trimmed = trimmed.substr(first, last - first + 1);
        }
        if (!trimmed.empty() && trimmed != sg->name) {
            executeCommand(std::make_unique<RenameSubgraphCommand>(sg->id, sg->name, std::move(trimmed)));
            sg = m_graph->getSubgraph(subgraphId);
            if (!sg) {
                ImGui::EndGroup();
                ImGui::PopID();
                return;
            }
            ensureCanvasViewFresh();
            card = findCachedSubgraphCardView(subgraphId);
        } else {
            std::snprintf(m_inspectedSubgraphNameBuf, sizeof(m_inspectedSubgraphNameBuf), "%s", sg->name.c_str());
        }
    }

    // Status pill
    const SubgraphHealth health = card ? card->health : SubgraphHealth::Ok;
    if (sg->muted) {
        drawStatusPill("MUTED", pal.statusMuted);
    } else if (m_graph->isSubgraphEffectivelyMuted(sg->id)) {
        drawStatusPill("MUTED (PARENT)", pal.statusMuted);
    } else if (health == SubgraphHealth::Error) {
        drawStatusPill("ERROR", pal.statusError);
    } else if (health == SubgraphHealth::Bottleneck) {
        drawStatusPill("BOTTLENECK", pal.statusBottleneck);
    } else if (health == SubgraphHealth::Warning) {
        drawStatusPill("WARNING", pal.statusWarning);
    } else if (health == SubgraphHealth::Muted) {
        drawStatusPill("ALL MUTED", pal.statusMuted);
    } else {
        drawStatusPill("OK", pal.statusOk);
    }
    ImGui::EndGroup();

    ImGui::SameLine();
    const float rightX = ImGui::GetWindowContentRegionMax().x - muteBtnSize;
    if (rightX > ImGui::GetCursorPosX()) {
        ImGui::SetCursorPosX(rightX);
    }
    if (ui_icons::muteToggleButton(
            "##sg_header_mute_btn",
            sg->muted,
            muteBtnSize,
            ImGui::GetColorU32(pal.statusWarning),
            ImGui::GetColorU32(pal.textMuted))) {
        executeCommand(std::make_unique<ToggleSubgraphMutedCommand>(sg->id, sg->muted, !sg->muted));
        ImGui::PopID();
        return;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(sg->muted ? "Unmute Subgraph (M)" : "Mute Subgraph (M)");
    }

    if (const auto parentMutingAnc = (sg->parent_id != kRootSubgraphId)
            ? m_graph->getEffectiveMutingAncestor(sg->parent_id)
            : std::nullopt;
        parentMutingAnc.has_value()) {
        const Subgraph* ancSg = m_graph->getSubgraph(*parentMutingAnc);
        const std::string ancName = (ancSg && !ancSg->name.empty())
            ? ancSg->name
            : ("Subgraph " + std::to_string(*parentMutingAnc));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(pal.statusMuted, "Effectively muted by parent subgraph '%s'", ancName.c_str());
        ImGui::PopTextWrapPos();
        std::string goLbl = "Go to '" + ancName + "'##sg_go_muting_anc";
        if (ImGui::SmallButton(goLbl.c_str())) {
            focusSubgraph(*parentMutingAnc, /*zoomToFit=*/false);
            ImGui::PopID();
            return;
        }
    }

    // Quick actions row
    if (ImGui::SmallButton("Step Into (E)##sg_step_in")) {
        enterSubgraph(sg->id, /*recordHistory=*/true);
        ImGui::PopID();
        return;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Ungroup (Ctrl+Shift+G)##sg_ungroup")) {
        selectCanvasItems({}, {sg->id}, /*append=*/false);
        ungroupSelectedSubgraphs();
        ImGui::PopID();
        return;
    }

    ImGui::Separator();

    // 2. Appearance & Boundary Options (collapsible, default closed)
    if (ImGui::CollapsingHeader("Appearance & Boundary###sg_appearance", ImGuiTreeNodeFlags_None)) {
        // Accent Color swatches (8 theme-safe presets + Reset)
        ImGui::TextDisabled("Accent Color:");
        const auto& presets = theme::getSubgraphAccentPresets();
        const float swatchSz = std::max(18.0f, fontSize * 1.15f);
        for (size_t i = 0; i < presets.size(); ++i) {
            const auto& preset = presets[i];
            if (i > 0) ImGui::SameLine(0.0f, 4.0f);
            ImGui::PushID(static_cast<int>(i));
            const ImVec4 col = pal.isDark ? preset.darkColor : preset.lightColor;
            const bool isActive = (sg->accent_color == preset.key);
            if (isActive) {
                ImGui::PushStyleColor(ImGuiCol_Border, pal.textPrimary);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.0f);
            }
            if (ImGui::ColorButton("##sg_swatch", col,
                                   ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoTooltip,
                                   ImVec2(swatchSz, swatchSz))) {
                if (sg->accent_color != preset.key) {
                    executeCommand(SetSubgraphStyleCommand::accentColor(sg->id, sg->accent_color, preset.key));
                    sg = m_graph->getSubgraph(subgraphId);
                    if (!sg) {
                        if (isActive) {
                            ImGui::PopStyleVar();
                            ImGui::PopStyleColor();
                        }
                        ImGui::PopID();
                        ImGui::PopID();
                        return;
                    }
                }
            }
            if (isActive) {
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", preset.label);
            }
            ImGui::PopID();
        }
        if (!sg->accent_color.empty()) {
            ImGui::SameLine(0.0f, 6.0f);
            if (ImGui::SmallButton("Reset##sg_accent_reset")) {
                executeCommand(SetSubgraphStyleCommand::accentColor(sg->id, sg->accent_color, ""));
                sg = m_graph->getSubgraph(subgraphId);
                if (!sg) {
                    ImGui::PopID();
                    return;
                }
            }
        }

        ImGui::Spacing();

        // Icon Override (Auto + clipped Resource/Machine picker)
        ImGui::TextDisabled("Card Icon:");
        const bool isAuto = (sg->icon.kind == SubgraphIconKind::Auto);
        if (isAuto) {
            ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        if (ImGui::SmallButton("Auto##sg_icon_auto") && !isAuto) {
            executeCommand(SetSubgraphStyleCommand::icon(
                sg->id, sg->icon, SubgraphIconSpec{SubgraphIconKind::Auto, ""}));
            sg = m_graph->getSubgraph(subgraphId);
            if (!sg) {
                if (isAuto) ImGui::PopStyleColor(2);
                ImGui::PopID();
                return;
            }
        }
        if (isAuto) {
            ImGui::PopStyleColor(2);
        }
        ImGui::SameLine();
        std::string iconBtnLabel = "Choose Icon...##sg_pick_icon";
        if (sg->icon.kind == SubgraphIconKind::Resource) {
            iconBtnLabel = "Resource: " + getResourceDisplayName(gameData, sg->icon.id) + "##sg_pick_icon";
        } else if (sg->icon.kind == SubgraphIconKind::Machine) {
            const Machine* m = gameData.findMachine(sg->icon.id);
            iconBtnLabel = "Machine: " + (m && !m->name.empty() ? m->name : sg->icon.id) + "##sg_pick_icon";
        }
        if (ImGui::SmallButton(iconBtnLabel.c_str())) {
            m_subgraphIconSearchBuf[0] = '\0';
            m_subgraphIconPickerTab = (sg->icon.kind == SubgraphIconKind::Machine) ? 1 : 0;
            ImGui::OpenPopup("##sg_icon_picker_popup");
        }
        if (ImGui::BeginPopup("##sg_icon_picker_popup")) {
            auto tabBtn = [&](const char* lbl, int idx) {
                const bool active = (m_subgraphIconPickerTab == idx);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
                }
                if (ImGui::SmallButton(lbl)) {
                    m_subgraphIconPickerTab = idx;
                }
                if (active) ImGui::PopStyleColor(2);
            };
            tabBtn("Resources##sg_ip_res", 0);
            ImGui::SameLine();
            tabBtn("Machines##sg_ip_mach", 1);
            ImGui::SameLine();
            if (ImGui::SmallButton("Auto##sg_ip_auto")) {
                executeCommand(SetSubgraphStyleCommand::icon(
                    sg->id, sg->icon, SubgraphIconSpec{SubgraphIconKind::Auto, ""}));
                ImGui::CloseCurrentPopup();
            }

            ImGui::SetNextItemWidth(240.0f);
            ImGui::InputTextWithHint("##sg_icon_search", "Filter...",
                                     m_subgraphIconSearchBuf, sizeof(m_subgraphIconSearchBuf));
            const std::string qLower = toLowerAsciiLocal(m_subgraphIconSearchBuf);
            ImGui::Separator();

            if (ImGui::BeginChild("##sg_icon_list", ImVec2(260.0f, 240.0f), false)) {
                if (m_subgraphIconPickerTab == 0) {
                    std::vector<const Resource*> matched;
                    matched.reserve(gameData.resources.size());
                    for (const Resource& res : gameData.resources) {
                        if (!qLower.empty()) {
                            const std::string hay = toLowerAsciiLocal(res.name + " " + res.id);
                            if (hay.find(qLower) == std::string::npos) continue;
                        }
                        matched.push_back(&res);
                    }
                    ImGuiListClipper clipper;
                    clipper.Begin(static_cast<int>(matched.size()));
                    while (clipper.Step()) {
                        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                            const Resource& res = *matched[static_cast<size_t>(i)];
                            const bool sel = (sg->icon.kind == SubgraphIconKind::Resource && sg->icon.id == res.id);
                            ImGui::PushID(res.id.c_str());
                            ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, res),
                                         ImVec2(fontSize, fontSize));
                            ImGui::SameLine();
                            const std::string& rName = res.name.empty() ? res.id : res.name;
                            if (ImGui::Selectable(rName.c_str(), sel)) {
                                executeCommand(SetSubgraphStyleCommand::icon(
                                    sg->id, sg->icon, SubgraphIconSpec{SubgraphIconKind::Resource, res.id}));
                                ImGui::CloseCurrentPopup();
                            }
                            ImGui::PopID();
                        }
                    }
                } else {
                    std::vector<const Machine*> matched;
                    matched.reserve(gameData.machines.size());
                    for (const Machine& mach : gameData.machines) {
                        if (!qLower.empty()) {
                            const std::string hay = toLowerAsciiLocal(mach.name + " " + mach.id);
                            if (hay.find(qLower) == std::string::npos) continue;
                        }
                        matched.push_back(&mach);
                    }
                    ImGuiListClipper clipper;
                    clipper.Begin(static_cast<int>(matched.size()));
                    while (clipper.Step()) {
                        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                            const Machine& mach = *matched[static_cast<size_t>(i)];
                            const bool sel = (sg->icon.kind == SubgraphIconKind::Machine && sg->icon.id == mach.id);
                            ImGui::PushID(mach.id.c_str());
                            ImGui::Image(IconCache::instance().getMachineIcon(m_iconPackageId, mach),
                                         ImVec2(fontSize, fontSize));
                            ImGui::SameLine();
                            const std::string& mName = mach.name.empty() ? mach.id : mach.name;
                            if (ImGui::Selectable(mName.c_str(), sel)) {
                                executeCommand(SetSubgraphStyleCommand::icon(
                                    sg->id, sg->icon, SubgraphIconSpec{SubgraphIconKind::Machine, mach.id}));
                                ImGui::CloseCurrentPopup();
                            }
                            ImGui::PopID();
                        }
                    }
                }
            }
            ImGui::EndChild();
            ImGui::EndPopup();

            sg = m_graph->getSubgraph(subgraphId);
            if (!sg) {
                ImGui::PopID();
                return;
            }
        }

        ImGui::Spacing();
        bool hideUnwired = sg->hide_unwired_pins;
        if (ImGui::Checkbox("Hide unwired pins##sg_hide_unwired", &hideUnwired) &&
            hideUnwired != sg->hide_unwired_pins) {
            executeCommand(SetSubgraphStyleCommand::hideUnwiredPins(sg->id, sg->hide_unwired_pins, hideUnwired));
            sg = m_graph->getSubgraph(subgraphId);
            if (!sg) {
                ImGui::PopID();
                return;
            }
            ensureCanvasViewFresh();
            card = findCachedSubgraphCardView(subgraphId);
        }
        if (card) {
            std::unordered_set<uint64_t> stubSet;
            for (const ProxyPinView& p : card->input_pins) {
                for (uint64_t tid : p.stub_terminal_ids) stubSet.insert(tid);
            }
            for (const ProxyPinView& p : card->output_pins) {
                for (uint64_t tid : p.stub_terminal_ids) stubSet.insert(tid);
            }
            if (!stubSet.empty()) {
                ImGui::Spacing();
                char promBtn[64];
                std::snprintf(promBtn, sizeof(promBtn), "Promote Terminals (%zu)##sg_insp_prom", stubSet.size());
                if (ImGui::SmallButton(promBtn)) {
                    promoteSubgraphStubTerminalsToParent(sg->id);
                    ImGui::PopID();
                    return;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Move internal Import/Export terminals to the parent canvas, keeping wires and constraints");
                }
                ImGui::SameLine();
                char unplugBtn[64];
                std::snprintf(unplugBtn, sizeof(unplugBtn), "Unplug (%zu)##sg_insp_unplug", stubSet.size());
                if (ImGui::SmallButton(unplugBtn)) {
                    unplugSubgraphStubTerminals(sg->id);
                    ImGui::PopID();
                    return;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Remove internal Import/Export terminals to expose unwired recipe ports directly");
                }
            }
        }
        ImGui::Spacing();
    }

    // 3. Summary: recursive counts + totals metrics
    if (card) {
        const size_t totalNodes = card->total_recipe_nodes + card->total_virtual_terminals;
        {
            ScopedFont mf(FontRegistry::resolveMathFont());
            if (card->total_nested_subgraphs > 0) {
                ImGui::Text("%zu %s · %zu %s",
                            totalNodes, totalNodes == 1 ? "node" : "nodes",
                            card->total_nested_subgraphs, card->total_nested_subgraphs == 1 ? "subgraph" : "subgraphs");
            } else {
                ImGui::Text("%zu %s",
                            totalNodes, totalNodes == 1 ? "node" : "nodes");
            }
        }
        if (!card->summary_metrics.empty()) {
            drawMetricsSummaryBlock(card->summary_metrics, "##sg_insp_metrics");
        }
    }

    ImGui::Spacing();

    // 4. Boundary Ports (collapsible, default open; per-resource groups collapse & virtualize for large subgraphs)
    if (card && ImGui::CollapsingHeader("Boundary Ports###sg_boundary_ports", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (card->input_pins.empty() && card->output_pins.empty()) {
            ImGui::TextDisabled("No boundary ports.");
        } else {
            size_t totalUnderlyingPorts = 0;
            for (const ProxyPinView& p : card->input_pins) {
                totalUnderlyingPorts += p.underlying_port_ids.size();
            }
            for (const ProxyPinView& p : card->output_pins) {
                totalUnderlyingPorts += p.underlying_port_ids.size();
            }
            const bool autoExpandResourcePins = (totalUnderlyingPorts <= 8);

            bool mutated = false;
            uint64_t deferredFocusNodeId = static_cast<uint64_t>(-1);

            auto drawSingleUnderlyingPort = [&](uint64_t portId, float fixedRowHeight) {
                const Port* port = m_graph->getPort(portId);
                const Node* owner = port ? m_graph->getNode(port->node_id) : nullptr;
                const float rowStartY = ImGui::GetCursorPosY();
                if (!port || !owner) {
                    if (fixedRowHeight > 0.0f) {
                        ImGui::SetCursorPosY(rowStartY + fixedRowHeight);
                    }
                    return;
                }

                ImGui::PushID(static_cast<int>(portId));
                std::string ownerLabel = owner->name.empty()
                    ? ("Node #" + std::to_string(owner->id))
                    : owner->name;
                if (owner->subgraph_id != subgraphId && owner->subgraph_id != kRootSubgraphId) {
                    const std::string subPath = m_graph->formatSubgraphPath(owner->subgraph_id);
                    if (!subPath.empty()) {
                        ownerLabel = subPath + " / " + ownerLabel;
                    }
                }
                const std::string pRate = formatResourceValueWithUnit(
                    *m_graph, port->resource_key, port->rate);
                const float goBtnW = ImGui::CalcTextSize("Go").x + ImGui::GetStyle().FramePadding.x * 2.0f + 4.0f;
                ImFont* mathFont = FontRegistry::resolveMathFont();
                const float rateW = mathFont
                    ? mathFont->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0.0f, pRate.c_str()).x
                    : ImGui::CalcTextSize(pRate.c_str()).x;
                const float sp = ImGui::GetStyle().ItemSpacing.x;
                const float maxOwnerW = std::max(36.0f, ImGui::GetContentRegionAvail().x - rateW - goBtnW - sp * 2.0f);
                const std::string truncOwner = truncateTextToWidth(ownerLabel, maxOwnerW);

                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("%s", truncOwner.c_str());
                if (truncOwner != ownerLabel && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", ownerLabel.c_str());
                }
                ImGui::SameLine();
                {
                    ScopedFont mf(mathFont);
                    ImGui::TextUnformatted(pRate.c_str());
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Go##bp_go")) {
                    deferredFocusNodeId = owner->id;
                    mutated = true;
                }

                if (!mutated) {
                    // Inline MathInput constraint + Mode selector
                    const std::string editExpr = m_graph->getPortConstraintEditExpr(port->id);
                    const std::string rateSuffix = m_graph->formatResourceRateSuffix(port->resource_key);
                    const float modeW = 86.0f;
                    const float inputW = std::max(70.0f, ImGui::GetContentRegionAvail().x - modeW - 4.0f);

                    MathInputConfig mcfg;
                    mcfg.label = "##bp_constraint";
                    mcfg.width = inputW;
                    mcfg.stored_formula = port->constraint_expr;
                    mcfg.edit_formula = editExpr;
                    mcfg.display_value_text = (port->user_constraint >= 0.0)
                        ? formatResourceValueWithUnit(*m_graph, port->resource_key, port->user_constraint)
                        : std::string{};
                    mcfg.stored_error = port->constraint_expr_error;
                    mcfg.placeholder = "Unconstrained";
                    mcfg.preview_unit_suffix = rateSuffix;
                    mcfg.eval_options.si_unit = resourceSiUnitSpec(gameData, port->resource_key);
                    mcfg.eval_options.allow_negative = false;
                    mcfg.display_precision = m_graph->getDisplayPrecision();
                    mcfg.allow_empty = true;
                    mcfg.show_inline_preview = true;

                    MathInputResult mres = drawMathInput(m_subgraphBoundaryPortMathSessions[port->id], mcfg);
                    if (mres.hovered && !mres.tooltip_addition.empty()) {
                        ImGui::SetTooltip("%s", mres.tooltip_addition.c_str());
                    }
                    if (mres.committed && mres.valid && mres.current_text != editExpr) {
                        executeCommand(std::make_unique<SetPortConstraintCommand>(
                            port->id, port->constraint_expr, port->constraint_expr_unit,
                            mres.current_text, m_graph->getRateUnit()));
                        mutated = true;
                    }

                    if (!mutated) {
                        ImGui::SameLine(0.0f, 4.0f);
                        const ConstraintMode resolvedMode = m_solver->getResolvedConstraintMode(port->id);
                        const std::string autoLbl = (resolvedMode != ConstraintMode::AUTO)
                            ? (std::string("Auto (") + constraintModeToString(resolvedMode) + ")")
                            : "Auto";
                        const std::string modePreview = (port->constraint_mode == ConstraintMode::AUTO)
                            ? "Auto"
                            : constraintModeToString(port->constraint_mode);
                        ImGui::SetNextItemWidth(modeW);
                        if (ImGui::BeginCombo("##bp_mode", modePreview.c_str())) {
                            auto modeOpt = [&](const char* lbl, ConstraintMode m) {
                                const bool sel = (port->constraint_mode == m);
                                if (ImGui::Selectable(lbl, sel) && !sel) {
                                    executeCommand(std::make_unique<SetPortConstraintModeCommand>(
                                        port->id, port->constraint_mode, m));
                                    mutated = true;
                                }
                                if (sel) ImGui::SetItemDefaultFocus();
                            };
                            modeOpt(autoLbl.c_str(), ConstraintMode::AUTO);
                            modeOpt("Limit", ConstraintMode::LIMIT);
                            modeOpt("Target", ConstraintMode::TARGET);
                            modeOpt("Push", ConstraintMode::PUSH);
                            ImGui::EndCombo();
                        }
                    }
                }

                ImGui::PopID();
                if (fixedRowHeight > 0.0f) {
                    ImGui::SetCursorPosY(rowStartY + fixedRowHeight);
                }
            };

            auto drawPinGroup = [&](const char* groupLabel, const ImVec4& hdrCol,
                                    const std::vector<ProxyPinView>& pins) {
                if (pins.empty() || mutated) return;
                ImGui::PushStyleColor(ImGuiCol_Text, hdrCol);
                ImGui::Text("%s (%zu)", groupLabel, pins.size());
                ImGui::PopStyleColor();

                for (size_t pi = 0; pi < pins.size() && !mutated; ++pi) {
                    const ProxyPinView& pin = pins[pi];
                    ImGui::PushID(static_cast<int>(pi));
                    ImGui::PushID(pin.is_output ? "out" : "in");

                    const float rowStartX = ImGui::GetCursorPosX();
                    const float rowStartY = ImGui::GetCursorPosY();
                    const ImGuiTreeNodeFlags pinNodeFlags =
                        ImGuiTreeNodeFlags_SpanAvailWidth |
                        ImGuiTreeNodeFlags_FramePadding |
                        ImGuiTreeNodeFlags_AllowOverlap |
                        (autoExpandResourcePins ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None);
                    const bool pinOpen = ImGui::TreeNodeEx("##bp_res_node", pinNodeFlags, "%s", "");

                    const float contentX = rowStartX + ImGui::GetTreeNodeToLabelSpacing();
                    ImGui::SameLine();
                    ImGui::SetCursorPosX(contentX);
                    const Resource* res = gameData.findResource(pin.resource_key);
                    const std::string resName = (res && !res->name.empty()) ? res->name : pin.resource_key;
                    if (res) {
                        const float iconYOff = std::max(0.0f, (ImGui::GetFrameHeight() - fontSize) * 0.5f);
                        ImGui::SetCursorPosY(rowStartY + iconYOff);
                        ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                                     ImVec2(fontSize, fontSize));
                        ImGui::SameLine(0.0f, 4.0f);
                        ImGui::SetCursorPosY(rowStartY);
                    }
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(resName.c_str());
                    ImGui::SameLine();
                    {
                        ScopedFont mf(FontRegistry::resolveMathFont());
                        const std::string rateStr = formatResourceDisplayRateWithUnit(
                            *m_graph, pin.resource_key, pin.wired_rate + pin.unwired_rate + pin.stub_rate);
                        ImGui::TextDisabled("%s", rateStr.c_str());
                        if (pin.excess_rate > 1e-4) {
                            ImGui::SameLine();
                            const std::string excStr = "+" + formatResourceValueWithUnit(
                                *m_graph, pin.resource_key, pin.excess_rate);
                            ImGui::TextColored(pal.statusWarning, "%s", excStr.c_str());
                        }
                        if (pin.underlying_port_ids.size() > 1) {
                            ImGui::SameLine();
                            ImGui::TextDisabled("(%zu)", pin.underlying_port_ids.size());
                        }
                    }

                    if (pinOpen) {
                        const size_t portCount = pin.underlying_port_ids.size();
                        constexpr size_t kClipThreshold = 8;
                        if (portCount <= kClipThreshold) {
                            for (uint64_t portId : pin.underlying_port_ids) {
                                if (mutated) break;
                                drawSingleUnderlyingPort(portId, /*fixedRowHeight=*/0.0f);
                            }
                        } else {
                            const float itemSpacingY = ImGui::GetStyle().ItemSpacing.y;
                            const float fixedRowH = ImGui::GetFrameHeight() * 2.0f + itemSpacingY * 2.0f;
                            const float childH = std::min(240.0f, fixedRowH * static_cast<float>(portCount) + 6.0f);
                            if (ImGui::BeginChild("##bp_ports_scroll", ImVec2(0.0f, childH), ImGuiChildFlags_Borders)) {
                                ImGuiListClipper clipper;
                                clipper.Begin(static_cast<int>(portCount), fixedRowH);
                                for (size_t idx = 0; idx < portCount; ++idx) {
                                    auto sIt = m_subgraphBoundaryPortMathSessions.find(pin.underlying_port_ids[idx]);
                                    if (sIt != m_subgraphBoundaryPortMathSessions.end() &&
                                        (sIt->second.active_id != 0 || sIt->second.swap_focus_next_frame)) {
                                        clipper.IncludeItemByIndex(static_cast<int>(idx));
                                    }
                                }
                                while (clipper.Step() && !mutated) {
                                    for (int idx = clipper.DisplayStart; idx < clipper.DisplayEnd && !mutated; ++idx) {
                                        drawSingleUnderlyingPort(
                                            pin.underlying_port_ids[static_cast<size_t>(idx)], fixedRowH);
                                    }
                                }
                            }
                            ImGui::EndChild();
                        }
                        ImGui::TreePop();
                    }

                    ImGui::PopID();
                    ImGui::PopID();
                }
            };

            drawPinGroup("Inputs", pal.statusInfo, card->input_pins);
            if (!mutated && !card->input_pins.empty() && !card->output_pins.empty()) {
                ImGui::Spacing();
            }
            drawPinGroup("Outputs", pal.statusOk, card->output_pins);
            if (deferredFocusNodeId != static_cast<uint64_t>(-1)) {
                ImGui::PopID();
                focusNode(deferredFocusNodeId, /*zoomToFit=*/false);
                return;
            }
            if (mutated) {
                ImGui::PopID();
                return;
            }
        }
        ImGui::Spacing();
    }

    // 5. Inner Nodes Bulk Edit (N) (collapsible, default closed, §8.1 / S15)
    {
        const size_t innerRecipeCount = card ? card->total_recipe_nodes : 0;
        char bulkHdr[96];
        std::snprintf(bulkHdr, sizeof(bulkHdr), "Inner Nodes Bulk Edit (%zu)###sg_inner_bulk_hdr",
                      innerRecipeCount);
        if (ImGui::CollapsingHeader(bulkHdr, ImGuiTreeNodeFlags_None)) {
            ensureSubgraphInnerBulkCacheFresh(subgraphId);
            drawBulkEditControls(m_cachedSubgraphInnerBulk, "##sg_inner_bulk", /*showInnerMuteToggle=*/true);
        }
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawPortalInspectorSection(uint64_t peerPortId) {
    ensureCanvasViewFresh();
    const BoundaryPortalView* portal = findCachedPortalView(peerPortId);
    if (!portal) {
        ImGui::TextDisabled("Boundary portal not found.");
        return;
    }

    const auto& gameData = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const float fontSize = ImGui::GetFontSize();
    const Node* peerNode = m_graph->getNode(portal->peer_node_id);
    const Resource* res = gameData.findResource(portal->resource_key);

    ImGui::PushID("##props_portal");

    // Header: Portal direction glyph + Resource icon + Peer Name + Direction pill
    const float headerIconSize = std::max(22.0f, fontSize * 1.35f);
    {
        const ImVec2 gPos = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(headerIconSize, headerIconSize));
        ui_icons::drawPortalDirectionGlyph(
            ImGui::GetWindowDrawList(),
            ImVec2(gPos.x + headerIconSize * 0.5f, gPos.y + headerIconSize * 0.5f),
            headerIconSize * 0.72f,
            portal->is_incoming,
            ImGui::GetColorU32(portal->is_incoming ? pal.portalIncomingAccent : pal.portalOutgoingAccent));
    }
    ImGui::SameLine();
    if (res) {
        ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                     ImVec2(headerIconSize, headerIconSize));
        ImGui::SameLine();
    }

    ImGui::BeginGroup();
    const std::string peerName = (peerNode && !peerNode->name.empty())
        ? peerNode->name
        : portal->peer_label;
    ImGui::TextUnformatted(peerName.c_str());
    drawStatusPill(portal->is_incoming ? "INCOMING PORTAL" : "OUTGOING PORTAL",
                   portal->is_incoming ? pal.portalIncomingAccent : pal.portalOutgoingAccent);
    if (portal->peer_muted) {
        ImGui::SameLine(0.0f, 4.0f);
        drawStatusPill("PEER MUTED", pal.statusMuted);
    }
    ImGui::EndGroup();

    ImGui::Separator();

    // Full peer subgraph path
    const std::string peerPath = (portal->peer_subgraph_id == kRootSubgraphId)
        ? "Root"
        : ("Root / " + m_graph->formatSubgraphPath(portal->peer_subgraph_id, " / "));
    ImGui::TextDisabled("Peer Location:");
    ImGui::SameLine();
    ImGui::TextWrapped("%s", peerPath.c_str());

    ImGui::TextDisabled("Resource:");
    ImGui::SameLine();
    ImGui::TextUnformatted((res && !res->name.empty()) ? res->name.c_str() : portal->resource_key.c_str());

    ImGui::TextDisabled("Total Flow:");
    ImGui::SameLine();
    {
        ScopedFont mf(FontRegistry::resolveMathFont());
        const std::string rateStr = formatResourceDisplayRateWithUnit(
            *m_graph, portal->resource_key, portal->total_rate);
        ImGui::TextUnformatted(rateStr.c_str());
    }

    ImGui::Spacing();
    if (ImGui::Button("Go to Peer Node (E)##portal_go_peer", ImVec2(-FLT_MIN, 0.0f))) {
        const uint64_t targetNodeId = portal->peer_node_id;
        ImGui::PopID();
        focusNode(targetNodeId, /*zoomToFit=*/false);
        return;
    }
    const char* detachLbl = portal->is_incoming
        ? "Detach to Local Import##portal_detach_term"
        : "Detach to Local Export##portal_detach_term";
    if (ImGui::Button(detachLbl, ImVec2(-FLT_MIN, 0.0f))) {
        ImGui::PopID();
        detachPortalToVirtualTerminal(peerPortId);
        return;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Replace this external boundary portal with a local Import/Export terminal at the same position");
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled("Crossing Wires (%zu):", portal->connection_ids.size());

    const std::vector<uint64_t> connIds = portal->connection_ids;
    for (uint64_t cid : connIds) {
        const Connection* conn = m_graph->getConnection(cid);
        if (!conn) continue;
        const uint64_t innerPortId = portal->is_incoming ? conn->to_port : conn->from_port;
        const Port* innerPort = m_graph->getPort(innerPortId);
        const Node* innerNode = innerPort ? m_graph->getNode(innerPort->node_id) : nullptr;
        if (!innerNode) continue;

        ImGui::PushID(static_cast<int>(cid));
        std::string innerLabel = innerNode->name.empty()
            ? ("Node #" + std::to_string(innerNode->id))
            : innerNode->name;
        if (innerNode->subgraph_id != m_activeSubgraphId && innerNode->subgraph_id != kRootSubgraphId) {
            const std::string pth = m_graph->formatSubgraphPath(innerNode->subgraph_id);
            if (!pth.empty()) {
                innerLabel = pth + " / " + innerLabel;
            }
        }
        ImGui::BulletText("%s", innerLabel.c_str());
        ImGui::SameLine();
        {
            ScopedFont mf(FontRegistry::resolveMathFont());
            const std::string cRate = formatResourceValueWithUnit(*m_graph, portal->resource_key, conn->rate);
            ImGui::TextDisabled("(%s)", cRate.c_str());
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Go##portal_wire_go")) {
            const uint64_t targetNid = innerNode->id;
            ImGui::PopID();
            ImGui::PopID();
            focusNode(targetNid, /*zoomToFit=*/false);
            return;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Disconnect##portal_wire_del")) {
            const uint64_t fromP = conn->from_port;
            const uint64_t toP = conn->to_port;
            executeCommand(std::make_unique<RemoveConnectionCommand>(fromP, toP));
            ImGui::PopID();
            ImGui::PopID();
            return;
        }
        ImGui::PopID();
    }

    if (!connIds.empty()) {
        ImGui::Spacing();
        if (ImGui::SmallButton("Disconnect Portal (Del)##portal_disc_all")) {
            if (auto cmd = buildDisconnectPortalCommand(peerPortId)) {
                executeCommand(std::move(cmd));
            }
            ImGui::PopID();
            return;
        }
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawMultiNodeInspectorSection() {
    ensureSharedInspectorCacheFresh();
    const SharedInspectorData& shared = m_cachedSharedInspector;

    ImGui::PushID("##bulk_inspector");

    // 1. Header: summary + quick Mute All / Unmute All + Group (Ctrl+G)
    const size_t sgCount = m_selectedSubgraphIds.size();
    const size_t directNodeCount = m_selectedNodeIds.size();
    if (sgCount > 0) {
        const size_t expandedCount = getExpandedSelectedNodeCount();
        if (directNodeCount > 0) {
            ImGui::Text("%zu %s, %zu %s selected (%zu total %s)",
                        sgCount, sgCount == 1 ? "subgraph" : "subgraphs",
                        directNodeCount, directNodeCount == 1 ? "node" : "nodes",
                        expandedCount, expandedCount == 1 ? "node" : "nodes");
        } else {
            ImGui::Text("%zu %s selected (%zu total %s)",
                        sgCount, sgCount == 1 ? "subgraph" : "subgraphs",
                        expandedCount, expandedCount == 1 ? "node" : "nodes");
        }
    } else {
        {
            ScopedFont mf(FontRegistry::resolveMathFont());
            ImGui::Text("%zu", shared.valid_node_ids.size());
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("nodes selected");
    }

    bool anyDirectUnmuted = false;
    for (uint64_t nid : m_selectedNodeIds) {
        if (const Node* n = m_graph->getNode(nid); n && !n->muted) {
            anyDirectUnmuted = true;
            break;
        }
    }
    if (!anyDirectUnmuted) {
        for (uint64_t sgId : m_selectedSubgraphIds) {
            if (const Subgraph* sg = m_graph->getSubgraph(sgId); sg && !sg->muted) {
                anyDirectUnmuted = true;
                break;
            }
        }
    }

    const char* muteLabel = anyDirectUnmuted ? "Mute All (M)##bulk_mute" : "Unmute All (M)##bulk_mute";
    if (ImGui::SmallButton(muteLabel)) {
        toggleMuteSelectedNodes();
        ImGui::PopID();
        return;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Group (Ctrl+G)##bulk_group")) {
        groupSelectedIntoSubgraph();
        ImGui::PopID();
        return;
    }

    ImGui::Separator();

    drawBulkEditControls(shared, "##bulk_controls", /*showInnerMuteToggle=*/false);

    ImGui::PopID();
}

void FactoryNodeEditor::drawInspectorPanel() {
    if (m_lastInspectedSelectionGen != m_selectionGen) {
        commitActiveParamEdit();
        m_paramMathSession.clear();
        m_inspectorMachineMathSession.clear();
        m_bulkParamMathSession.clear();
        m_subgraphBoundaryPortMathSessions.clear();
        m_lastInspectedSelectionGen = m_selectionGen;
    }

    pruneDeletedSelectionIds();

    const size_t nodeCount = m_selectedNodeIds.size();
    const size_t sgCount = m_selectedSubgraphIds.size();
    const size_t portalCount = m_selectedPortalIds.size();

    if (nodeCount == 0 && sgCount == 0 && portalCount == 0) {
        const auto& gameData = m_graph->getGameData();
        const theme::ThemePalette& pal = theme::getActiveThemePalette();
        ImGui::TextWrapped("Select one or more nodes or subgraphs to inspect or bulk-edit.");
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextDisabled("Active Project");
        if (ImGui::BeginTable("##inspector_summary", 2, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Key", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Val", ImGuiTableColumnFlags_WidthFixed);
            auto rowText = [](const char* k, const std::string& v, bool math) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", k);
                ImGui::TableNextColumn();
                if (math) {
                    ScopedFont mf(FontRegistry::resolveMathFont());
                    ImGui::TextUnformatted(v.c_str());
                } else {
                    ImGui::TextUnformatted(v.c_str());
                }
            };
            std::string packDisp = gameData.game.name.empty() ? gameData.game.id : gameData.game.name;
            if (!gameData.game.data_version.empty()) {
                packDisp += " " + gameData.game.data_version;
            }
            rowText("Game Pack", packDisp, false);
            rowText("Nodes", std::to_string(m_graph->getNodes().size()), true);
            if (!m_graph->getSubgraphs().empty()) {
                rowText("Subgraphs", std::to_string(m_graph->getSubgraphs().size()), true);
            }
            rowText("Connections", std::to_string(m_graph->getConnections().size()), true);
            char msBuf[32];
            std::snprintf(msBuf, sizeof(msBuf), "%.2f ms", m_debugInfo.lastTotalSolveDurationMs);
            rowText("Last Solve", msBuf, true);
            ImGui::EndTable();
        }
        const ProblemCounts counts = getProblemCounts();
        if (counts.total() > 0) {
            ImGui::Spacing();
            ImGui::TextColored(counts.errors > 0 ? pal.statusError : pal.statusWarning,
                               "%zu problem(s) in project", counts.total());
        }
    } else if (sgCount == 1 && nodeCount == 0 && portalCount == 0) {
        drawSubgraphInspectorSection(m_selectedSubgraphIds[0]);
    } else if (portalCount == 1 && nodeCount == 0 && sgCount == 0) {
        drawPortalInspectorSection(m_selectedPortalIds[0]);
    } else if (nodeCount == 1 && sgCount == 0 && portalCount == 0) {
        drawNodePropertiesSection(m_selectedNodeIds[0]);
    } else if (nodeCount > 0 || sgCount > 0) {
        drawMultiNodeInspectorSection();
    } else {
        // Multiple boundary portals selected
        ImGui::Text("%zu boundary portals selected", portalCount);
        if (ImGui::SmallButton("Disconnect Selected Portals (Del)##multi_portal_disc")) {
            auto cmd = std::make_unique<CompositeCommand>("Disconnect Selected Portals");
            const std::vector<uint64_t> pIds = m_selectedPortalIds;
            for (uint64_t ppId : pIds) {
                if (auto sub = buildDisconnectPortalCommand(ppId)) {
                    cmd->addCommand(std::move(sub));
                }
            }
            if (!cmd->isEmpty()) {
                executeCommand(std::move(cmd));
            }
        }
    }
}

