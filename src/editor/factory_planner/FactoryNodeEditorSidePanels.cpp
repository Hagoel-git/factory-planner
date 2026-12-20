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

void FactoryNodeEditor::drawProjectGlobalsSection(
    const std::vector<std::string>* filterGlobalIds,
    bool showResetButton) {
    const auto& gameData = m_graph->getGameData();
    if (gameData.globals.empty()) {
        ImGui::TextDisabled("No project globals defined in this game pack.");
        return;
    }

    ImGui::PushID(filterGlobalIds != nullptr ? "##project_globals_group" : "##project_globals");

    struct GlobalEntry {
        const gamedata::ParameterDef* def;
        gamedata::EvaluatedParamUi ui;
    };

    std::vector<GlobalEntry> entries;
    {
        const auto& resolved = m_graph->getResolvedGlobals();
        auto considerGlobal = [&](const gamedata::ParameterDef& gdef) {
            gamedata::EvaluatedParamUi ui = resolveEffectiveGlobalUi(gameData, resolved, gdef);
            const auto stIt = resolved.status_by_global.find(gdef.id);
            const gamedata::EvalStatus status = (stIt != resolved.status_by_global.end())
                ? stIt->second
                : gamedata::EvalStatus::OK;
            const auto msgIt = resolved.messages_by_global.find(gdef.id);
            const bool hasMessages = (msgIt != resolved.messages_by_global.end() && !msgIt->second.empty());
            if (!ui.visible && status == gamedata::EvalStatus::OK && !hasMessages) {
                return;
            }
            entries.push_back(GlobalEntry{&gdef, std::move(ui)});
        };

        if (filterGlobalIds != nullptr) {
            for (const std::string& gid : *filterGlobalIds) {
                if (const gamedata::ParameterDef* gdef = gameData.findGlobal(gid)) {
                    considerGlobal(*gdef);
                }
            }
        } else {
            for (const auto& gdef : gameData.globals) {
                considerGlobal(gdef);
            }
        }
    }

    if (entries.empty()) {
        ImGui::TextDisabled("No visible project globals.");
    } else if (filterGlobalIds != nullptr) {
        // Explicit globals_group preserves pack-declared order directly without re-grouping
        for (const auto& entry : entries) {
            const gamedata::ParameterDef* gdef = entry.def;
            const auto& curResolved = m_graph->getResolvedGlobals();
            gamedata::EvaluatedParamUi curUi = resolveEffectiveGlobalUi(gameData, curResolved, *gdef);
            if (curUi.visible) {
                drawParameterWidget(/*isGlobal=*/true, 0, *gdef, curUi,
                                    /*inNodeBody=*/false, -FLT_MIN, nullptr);
            } else {
                const auto stIt = curResolved.status_by_global.find(gdef->id);
                const gamedata::EvalStatus st = (stIt != curResolved.status_by_global.end())
                    ? stIt->second
                    : gamedata::EvalStatus::OK;
                if (st != gamedata::EvalStatus::OK) {
                    const std::string& lbl = gdef->label.empty() ? gdef->id : gdef->label;
                    ImGui::TextColored(evalStatusColor(st), "%s [%s]",
                                       lbl.c_str(), evalStatusLabel(st));
                }
            }
            const auto& postResolved = m_graph->getResolvedGlobals();
            if (auto msgIt = postResolved.messages_by_global.find(gdef->id);
                msgIt != postResolved.messages_by_global.end()) {
                for (const auto& msg : msgIt->second) {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(evalStatusColor(msg.severity), "%s: %s",
                                       evalStatusLabel(msg.severity), msg.text.c_str());
                    ImGui::PopTextWrapPos();
                }
            }
        }
    } else {
        // Group globals by ui.group in first-appearance order (matching drawNodeParameters)
        std::vector<std::string> groupOrder;
        std::unordered_map<std::string, std::vector<size_t>> groupedIndices;
        for (size_t i = 0; i < entries.size(); ++i) {
            const std::string& grp = entries[i].def->ui.group;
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
                const gamedata::ParameterDef* gdef = entries[idx].def;
                const auto& curResolved = m_graph->getResolvedGlobals();
                gamedata::EvaluatedParamUi curUi = resolveEffectiveGlobalUi(gameData, curResolved, *gdef);

                if (curUi.visible) {
                    drawParameterWidget(/*isGlobal=*/true, 0, *gdef, curUi,
                                        /*inNodeBody=*/false, -FLT_MIN, nullptr);
                } else {
                    const auto stIt = curResolved.status_by_global.find(gdef->id);
                    const gamedata::EvalStatus st = (stIt != curResolved.status_by_global.end())
                        ? stIt->second
                        : gamedata::EvalStatus::OK;
                    if (st != gamedata::EvalStatus::OK) {
                        const std::string& lbl = gdef->label.empty() ? gdef->id : gdef->label;
                        ImGui::TextColored(evalStatusColor(st), "%s [%s]",
                                           lbl.c_str(), evalStatusLabel(st));
                    }
                }

                const auto& postResolved = m_graph->getResolvedGlobals();
                if (auto msgIt = postResolved.messages_by_global.find(gdef->id);
                    msgIt != postResolved.messages_by_global.end()) {
                    for (const auto& msg : msgIt->second) {
                        ImGui::PushTextWrapPos(0.0f);
                        ImGui::TextColored(evalStatusColor(msg.severity), "%s: %s",
                                           evalStatusLabel(msg.severity), msg.text.c_str());
                        ImGui::PopTextWrapPos();
                    }
                }
            }
        }
    }

    if (showResetButton) {
        ImGui::Spacing();
        ImGui::BeginDisabled(m_graph->getGlobals().empty() && m_graph->getGlobalExprs().empty());
        if (ImGui::SmallButton("Reset to Defaults##reset_globals")) {
            resetProjectGlobals();
        }
        ImGui::EndDisabled();
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawGlobalsPanel() {
    drawProjectGlobalsSection(nullptr, /*showResetButton=*/true);
}

void FactoryNodeEditor::drawProblemsPanel(bool* requestFocusGlobalsOut) {
    ensureProblemsCacheFresh();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const ProblemCounts& counts = m_cachedProblemCounts;

    // Filter pills bar
    auto filterPill = [&](const char* label, size_t count, ProblemFilter filter, const ImVec4& accent) {
        const bool active = (m_problemFilter == filter);
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%s (%zu)##pf_%s", label, count, label);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(accent.x, accent.y, accent.z, 0.28f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(accent.x, accent.y, accent.z, 0.40f));
        }
        if (ImGui::SmallButton(buf)) {
            m_problemFilter = filter;
        }
        if (active) {
            ImGui::PopStyleColor(2);
        }
    };

    filterPill("All", counts.total(), ProblemFilter::All, pal.accent);
    ImGui::SameLine();
    filterPill("Errors", counts.errors, ProblemFilter::Errors, pal.statusError);
    ImGui::SameLine();
    filterPill("Warnings", counts.warnings, ProblemFilter::Warnings, pal.statusWarning);
    ImGui::SameLine();
    filterPill("Bottlenecks", counts.bottlenecks, ProblemFilter::Bottlenecks, pal.statusBottleneck);

    // Inline text filter
    ImGui::SameLine();
    const float clearBtnSize = ImGui::GetFrameHeight();
    const float searchW = std::max(100.0f, ImGui::GetContentRegionAvail().x -
                                           (m_problemSearchBuf[0] != '\0' ? clearBtnSize + 4.0f : 0.0f));
    ImGui::SetNextItemWidth(searchW);
    ImGui::InputTextWithHint("##problems_filter", "Filter problems...",
                             m_problemSearchBuf, sizeof(m_problemSearchBuf));
    if (m_problemSearchBuf[0] != '\0') {
        ImGui::SameLine(0.0f, 4.0f);
        if (ui_icons::closeIconButton("##clear_problems_filter", clearBtnSize,
                                      ImGui::GetColorU32(pal.textMuted))) {
            m_problemSearchBuf[0] = '\0';
        }
    }

    ImGui::Separator();

    const std::string queryLower = toLowerAsciiLocal(m_problemSearchBuf);
    std::vector<size_t> visibleIndices;
    visibleIndices.reserve(m_cachedProblems.size());
    for (size_t i = 0; i < m_cachedProblems.size(); ++i) {
        const GraphProblem& p = m_cachedProblems[i];
        if (m_problemFilter == ProblemFilter::Errors && p.severity != ProblemSeverity::Error) continue;
        if (m_problemFilter == ProblemFilter::Warnings && p.severity != ProblemSeverity::Warning) continue;
        if (m_problemFilter == ProblemFilter::Bottlenecks && p.severity != ProblemSeverity::Bottleneck) continue;
        if (!queryLower.empty()) {
            const std::string hay = toLowerAsciiLocal(p.tag + " " + p.subgraph_path + " " + p.subject + " " + p.message);
            if (hay.find(queryLower) == std::string::npos) continue;
        }
        visibleIndices.push_back(i);
    }

    if (visibleIndices.empty()) {
        if (m_cachedProblems.empty()) {
            ImGui::TextDisabled("No problems detected in active project.");
        } else {
            ImGui::TextDisabled("No problems match the current filter.");
        }
        return;
    }

    const ImGuiTableFlags tableFlags = ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
                                       ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##problems_table", 3, tableFlags)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Severity", ImGuiTableColumnFlags_WidthFixed, 130.0f);
        ImGui::TableSetupColumn("Target", ImGuiTableColumnFlags_WidthStretch, 0.30f);
        ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthStretch, 0.70f);
        ImGui::TableHeadersRow();

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(visibleIndices.size()));
        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                const GraphProblem& p = m_cachedProblems[visibleIndices[static_cast<size_t>(row)]];
                ImGui::PushID(row);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();

                const ImVec4 sevCol = (p.severity == ProblemSeverity::Error)
                    ? pal.statusError
                    : (p.severity == ProblemSeverity::Bottleneck ? pal.statusBottleneck : pal.statusWarning);
                const float iconSize = std::max(12.0f, ImGui::GetFontSize() * 0.85f);
                const ImVec2 rowStart = ImGui::GetCursorScreenPos();
                const float rowH = ImGui::GetTextLineHeightWithSpacing();

                const bool clicked = ImGui::Selectable("##prob_row", false,
                                                       ImGuiSelectableFlags_SpanAllColumns |
                                                       ImGuiSelectableFlags_AllowDoubleClick |
                                                       ImGuiSelectableFlags_AllowOverlap,
                                                       ImVec2(0.0f, rowH));
                const bool doubleClicked = clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                if (clicked) {
                    if (p.target_kind == ProblemTargetKind::ProjectGlobal) {
                        if (requestFocusGlobalsOut) {
                            *requestFocusGlobalsOut = true;
                        }
                    } else if (p.target_kind == ProblemTargetKind::Connection &&
                               p.connection_id != static_cast<uint64_t>(-1)) {
                        focusConnection(p.connection_id);
                    } else if (p.node_id != static_cast<uint64_t>(-1)) {
                        focusNode(p.node_id, /*zoomToFit=*/doubleClicked);
                    }
                }

                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 iconCenter(rowStart.x + iconSize * 0.5f + 2.0f,
                                        rowStart.y + rowH * 0.5f);
                if (p.severity == ProblemSeverity::Error) {
                    ui_icons::drawErrorCircle(dl, iconCenter, iconSize, ImGui::GetColorU32(sevCol));
                } else if (p.severity == ProblemSeverity::Bottleneck) {
                    ui_icons::drawBottleneckGlyph(dl, iconCenter, iconSize, ImGui::GetColorU32(sevCol));
                } else {
                    ui_icons::drawWarningTriangle(dl, iconCenter, iconSize, ImGui::GetColorU32(sevCol));
                }

                ImGui::SetCursorScreenPos(ImVec2(rowStart.x + iconSize + 8.0f,
                                                 rowStart.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f));
                ImGui::TextColored(sevCol, "%s", p.tag.c_str());

                ImGui::TableNextColumn();
                if (!p.subgraph_path.empty()) {
                    ImGui::TextDisabled("%s / ", p.subgraph_path.c_str());
                    ImGui::SameLine(0.0f, 0.0f);
                }
                ImGui::TextUnformatted(p.subject.c_str());

                ImGui::TableNextColumn();
                uint64_t primaryCauseNodeId = static_cast<uint64_t>(-1);
                if (p.severity == ProblemSeverity::Bottleneck) {
                    for (const auto& cause : p.causes) {
                        if (cause.node_id != static_cast<uint64_t>(-1)) {
                            primaryCauseNodeId = cause.node_id;
                            break;
                        }
                    }
                }
                if (primaryCauseNodeId != static_cast<uint64_t>(-1)) {
                    const float btnW = ImGui::CalcTextSize("Go to Cause").x + ImGui::GetStyle().FramePadding.x * 2.0f + 4.0f;
                    const float availW = ImGui::GetContentRegionAvail().x;
                    const float textW = std::max(40.0f, availW - btnW - 6.0f);
                    const std::string truncMsg = truncateTextToWidth(p.message, textW);
                    ImGui::TextUnformatted(truncMsg.c_str());
                    if (ImGui::IsItemHovered() && truncMsg != p.message) {
                        ImGui::SetTooltip("%s", p.message.c_str());
                    }
                    ImGui::SameLine(0.0f, 6.0f);
                    const float rightX = ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - btnW);
                    ImGui::SetCursorPosX(rightX);
                    if (ImGui::SmallButton("Go to Cause##prob_cause")) {
                        focusNode(primaryCauseNodeId, /*zoomToFit=*/false);
                    }
                } else {
                    ImGui::TextUnformatted(p.message.c_str());
                }

                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
}

void FactoryNodeEditor::drawExplorerSubgraphBranch(
    const ExplorerSubgraphNode& branch,
    const std::unordered_set<uint64_t>& selectedNodes,
    const std::unordered_set<uint64_t>& selectedSubgraphs,
    int depth) {
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const auto& gameData = m_graph->getGameData();
    const float fontSize = ImGui::GetFontSize();
    const float rowH = std::max(22.0f, fontSize + 6.0f);
    const float iconSize = std::max(14.0f, fontSize * 0.95f);
    ImFont* mathFont = FontRegistry::resolveMathFont();

    ImGui::PushID(static_cast<int>(branch.subgraph_id));

    const bool isRoot = (branch.subgraph_id == kRootSubgraphId);
    const bool isActiveScope = (branch.subgraph_id == m_activeSubgraphId);
    const bool isSelectedCard = (!isRoot && selectedSubgraphs.contains(branch.subgraph_id));

    if (m_cachedExplorerTree.query_active &&
        (isRoot || branch.has_matching_descendant || branch.direct_matches_query)) {
        ImGui::SetNextItemOpen(true, ImGuiCond_Always);
    }

    ImGuiTreeNodeFlags flags =
        ImGuiTreeNodeFlags_OpenOnArrow |
        ImGuiTreeNodeFlags_OpenOnDoubleClick |
        ImGuiTreeNodeFlags_SpanAvailWidth |
        ImGuiTreeNodeFlags_FramePadding;
    if (isRoot) {
        flags |= ImGuiTreeNodeFlags_DefaultOpen;
    }
    if (isSelectedCard || isActiveScope) {
        flags |= ImGuiTreeNodeFlags_Selected;
    }
    if (branch.child_subgraphs.empty() && branch.direct_nodes.empty()) {
        flags |= ImGuiTreeNodeFlags_Leaf;
    }

    if (isActiveScope && !isSelectedCard) {
        ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.18f));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.28f));
    }

    const ImVec2 headerMin = ImGui::GetCursorScreenPos();
    const float headerAvailW = ImGui::GetContentRegionAvail().x;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f, 2.0f));
    char treeId[48];
    std::snprintf(treeId, sizeof(treeId), "###exp_sg_%" PRIu64, branch.subgraph_id);
    const bool opened = ImGui::TreeNodeEx(treeId, flags);
    const ImVec2 headerMax = ImGui::GetItemRectMax();
    ImGui::PopStyleVar();

    if (isActiveScope && !isSelectedCard) {
        ImGui::PopStyleColor(2);
    }

    // Handle single-click (focus card / navigate to parent) and double-click (enter subgraph)
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !ImGui::IsItemToggledOpen()) {
        const bool dbl = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
        if (isRoot) {
            if (m_activeSubgraphId != kRootSubgraphId) {
                enterSubgraph(kRootSubgraphId, /*recordHistory=*/true);
            }
        } else if (dbl) {
            enterSubgraph(branch.subgraph_id, /*recordHistory=*/true);
        } else {
            focusSubgraph(branch.subgraph_id, /*zoomToFit=*/false);
        }
    }

    if (ImGui::IsItemHovered()) {
        if (isRoot) {
            ImGui::SetTooltip("Root canvas (%zu %s)",
                              branch.total_node_count,
                              branch.total_node_count == 1 ? "node" : "nodes");
        } else {
            ImGui::SetTooltip("%s (%zu %s)\nClick to focus card · Double-click to step in",
                              branch.name.c_str(),
                              branch.total_node_count,
                              branch.total_node_count == 1 ? "node" : "nodes");
        }
    }

    // Custom draw subgraph row contents inside TreeNodeEx bounds
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float hdrH = std::max(rowH, headerMax.y - headerMin.y);
        const float midY = headerMin.y + hdrH * 0.5f;
        float xCursor = headerMin.x + ImGui::GetFontSize() + ImGui::GetStyle().FramePadding.x * 2.0f + 2.0f;

        if (!isRoot) {
            const ImVec4 accentCol = theme::resolveSubgraphAccentColor(pal, branch.accent_color);
            // Accent dot
            const float accR = 3.0f;
            dl->AddCircleFilled(ImVec2(xCursor + accR, midY), accR, ImGui::GetColorU32(accentCol));
            xCursor += accR * 2.0f + 5.0f;

            // Subgraph icon (explicit Resource/Machine icon or vector subgraph glyph)
            bool drewIcon = false;
            if (branch.icon.kind == SubgraphIconKind::Resource && !branch.icon.id.empty()) {
                if (const Resource* res = gameData.findResource(branch.icon.id)) {
                    const float iy = midY - iconSize * 0.5f;
                    dl->AddImage(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                                 ImVec2(xCursor, iy), ImVec2(xCursor + iconSize, iy + iconSize));
                    drewIcon = true;
                }
            } else if (branch.icon.kind == SubgraphIconKind::Machine && !branch.icon.id.empty()) {
                if (const Machine* mach = gameData.findMachine(branch.icon.id)) {
                    const float iy = midY - iconSize * 0.5f;
                    dl->AddImage(IconCache::instance().getMachineIcon(m_iconPackageId, *mach),
                                 ImVec2(xCursor, iy), ImVec2(xCursor + iconSize, iy + iconSize));
                    drewIcon = true;
                }
            }
            if (!drewIcon) {
                ui_icons::drawSubgraphGlyph(
                    dl, ImVec2(xCursor + iconSize * 0.5f, midY), iconSize * 0.85f,
                    ImGui::GetColorU32(branch.effectively_muted ? pal.statusMuted : accentCol));
            }
            xCursor += iconSize + 6.0f;
        }

        // Right-aligned health dot + recursive node count
        const float dotRadius = 3.5f;
        const float dotCenterX = headerMin.x + headerAvailW - dotRadius - 6.0f;
        if (!isRoot) {
            ImVec4 dotCol = pal.statusOk;
            switch (branch.health) {
                case ExplorerNodeHealth::Ok:         dotCol = pal.statusOk; break;
                case ExplorerNodeHealth::Warning:    dotCol = pal.statusWarning; break;
                case ExplorerNodeHealth::Bottleneck: dotCol = pal.statusBottleneck; break;
                case ExplorerNodeHealth::Error:      dotCol = pal.statusError; break;
                case ExplorerNodeHealth::Muted:      dotCol = pal.statusMuted; break;
            }
            ui_icons::drawStatusDot(dl, ImVec2(dotCenterX, midY), dotRadius, ImGui::GetColorU32(dotCol));
        }

        char countBuf[48];
        if (m_cachedExplorerTree.query_active) {
            std::snprintf(countBuf, sizeof(countBuf), "(%zu/%zu)",
                          branch.matched_node_count, branch.total_node_count);
        } else {
            std::snprintf(countBuf, sizeof(countBuf), "(%zu)", branch.total_node_count);
        }
        const ImVec2 countSz = mathFont
            ? mathFont->CalcTextSizeA(fontSize * 0.92f, FLT_MAX, 0.0f, countBuf)
            : ImGui::CalcTextSize(countBuf);
        const float countX = (isRoot ? (headerMin.x + headerAvailW - 6.0f) : (dotCenterX - dotRadius - 8.0f)) - countSz.x;
        if (countX > xCursor + 20.0f) {
            dl->AddText(mathFont, fontSize * 0.92f,
                        ImVec2(countX, midY - countSz.y * 0.5f),
                        ImGui::GetColorU32(pal.textMuted), countBuf);
        }

        const float maxNameW = std::max(16.0f, countX - xCursor - 6.0f);
        const std::string dispName = truncateTextToWidth(branch.name, maxNameW);
        const ImVec4 nameCol = branch.effectively_muted ? pal.textMuted : pal.textPrimary;
        dl->AddText(ImVec2(xCursor, midY - ImGui::GetTextLineHeight() * 0.5f),
                    ImGui::GetColorU32(nameCol), dispName.c_str());
    }

    if (opened) {
        // Render child subgraphs recursively
        for (const ExplorerSubgraphNode& child : branch.child_subgraphs) {
            drawExplorerSubgraphBranch(child, selectedNodes, selectedSubgraphs, depth + 1);
        }

        // Render direct nodes
        for (const ExplorerNodeEntry& entry : branch.direct_nodes) {
            const bool isSel = selectedNodes.contains(entry.node_id);

            ImGui::PushID(static_cast<int>(entry.node_id));
            const ImVec2 rowMin = ImGui::GetCursorScreenPos();
            const float availW = ImGui::GetContentRegionAvail().x;

            const bool clicked = ImGui::Selectable("##exp_row", isSel,
                                                   ImGuiSelectableFlags_AllowDoubleClick,
                                                   ImVec2(availW, rowH));
            const bool doubleClicked = clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            if (clicked) {
                if (ImGui::GetIO().KeyShift && entry.subgraph_id == m_activeSubgraphId) {
                    selectNodes({entry.node_id}, /*append=*/true);
                } else {
                    focusNode(entry.node_id, /*zoomToFit=*/doubleClicked);
                }
            }

            if (ImGui::IsItemHovered()) {
                if (entry.kind != NodeKind::Recipe) {
                    ImGui::SetTooltip("%s (%s)", entry.display_name.c_str(),
                                      entry.kind == NodeKind::ResourceSource ? "Resource Import" : "Resource Export");
                } else if (!entry.machine_name.empty()) {
                    ImGui::SetTooltip("%s (%s)", entry.display_name.c_str(), entry.machine_name.c_str());
                }
            }

            ImDrawList* dl = ImGui::GetWindowDrawList();
            float xCursor = rowMin.x + 4.0f;

            // Dynamic machine icon (or resource icon for virtual terminals)
            if (entry.kind != NodeKind::Recipe) {
                if (const Resource* res = gameData.findResource(entry.virtual_resource_key)) {
                    const ImTextureID icon = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                    const float iconY = rowMin.y + (rowH - iconSize) * 0.5f;
                    dl->AddImage(icon, ImVec2(xCursor, iconY), ImVec2(xCursor + iconSize, iconY + iconSize));
                    xCursor += iconSize + 6.0f;
                }
            } else if (const Machine* mach = gameData.findMachine(entry.machine_key)) {
                ImTextureID icon = entry.variant_icon_id.empty()
                    ? IconCache::instance().getMachineIcon(m_iconPackageId, *mach)
                    : IconCache::instance().getMachineIcon(m_iconPackageId, *mach, entry.variant_icon_id);
                const float iconY = rowMin.y + (rowH - iconSize) * 0.5f;
                dl->AddImage(icon, ImVec2(xCursor, iconY), ImVec2(xCursor + iconSize, iconY + iconSize));
                xCursor += iconSize + 6.0f;
            }

            // Right-aligned status dot + tabular machine count
            const float dotRadius = 3.5f;
            const float dotCenterX = rowMin.x + availW - dotRadius - 6.0f;
            const float midY = rowMin.y + rowH * 0.5f;
            ImVec4 dotCol = pal.statusOk;
            switch (entry.health) {
                case ExplorerNodeHealth::Ok:         dotCol = pal.statusOk; break;
                case ExplorerNodeHealth::Warning:    dotCol = pal.statusWarning; break;
                case ExplorerNodeHealth::Bottleneck: dotCol = pal.statusBottleneck; break;
                case ExplorerNodeHealth::Error:      dotCol = pal.statusError; break;
                case ExplorerNodeHealth::Muted:      dotCol = pal.statusMuted; break;
            }
            ui_icons::drawStatusDot(dl, ImVec2(dotCenterX, midY), dotRadius, ImGui::GetColorU32(dotCol));

            const std::string countText = entry.muted
                ? "muted"
                : (entry.kind == NodeKind::ResourceSource
                       ? "Import"
                       : (entry.kind == NodeKind::ResourceSink
                              ? "Export"
                              : numfmt::formatNumber(entry.machine_count, m_graph->getDisplayPrecision())));
            const ImVec4 countCol = entry.muted
                ? pal.textMuted
                : (entry.kind == NodeKind::ResourceSource
                       ? pal.terminalSourceAccent
                       : (entry.kind == NodeKind::ResourceSink ? pal.terminalSinkAccent : pal.textPrimary));
            const ImVec2 countSz = mathFont
                ? mathFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, countText.c_str())
                : ImGui::CalcTextSize(countText.c_str());
            const float countX = dotCenterX - dotRadius - 8.0f - countSz.x;
            if (countX > xCursor + 24.0f) {
                dl->AddText(mathFont, fontSize,
                            ImVec2(countX, rowMin.y + (rowH - countSz.y) * 0.5f),
                            ImGui::GetColorU32(countCol),
                            countText.c_str());
            }

            // Truncated node display name
            const float maxNameW = std::max(16.0f, countX - xCursor - 8.0f);
            const std::string dispName = truncateTextToWidth(entry.display_name, maxNameW);
            dl->AddText(ImVec2(xCursor, rowMin.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f),
                        ImGui::GetColorU32(entry.muted ? pal.textMuted : pal.textPrimary),
                        dispName.c_str());

            ImGui::PopID();
        }

        if (isRoot && branch.child_subgraphs.empty() && branch.direct_nodes.empty()) {
            ImGui::TextDisabled(
                (m_graph->getNodes().empty() && m_graph->getSubgraphs().empty())
                    ? "Graph is empty."
                    : "No nodes or subgraphs match search.");
        }

        ImGui::TreePop();
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawGraphExplorerPanel(bool focusSearch) {
    const theme::ThemePalette& pal = theme::getActiveThemePalette();

    // Search input row with vector magnifier + clear button
    const float frameH = ImGui::GetFrameHeight();
    const float iconPad = frameH;
    const ImVec2 searchStartPos = ImGui::GetCursorScreenPos();
    const float clearBtnW = (m_explorerSearchBuf[0] != '\0') ? (frameH + 4.0f) : 0.0f;
    const float inputW = std::max(80.0f, ImGui::GetContentRegionAvail().x - iconPad - clearBtnW);

    ImGui::Dummy(ImVec2(iconPad, frameH));
    ui_icons::drawSearchMagnifier(
        ImGui::GetWindowDrawList(),
        ImVec2(searchStartPos.x + iconPad * 0.5f, searchStartPos.y + frameH * 0.5f),
        std::max(12.0f, ImGui::GetFontSize() * 0.85f),
        ImGui::GetColorU32(pal.textMuted));

    ImGui::SameLine(0.0f, 0.0f);
    if (focusSearch) {
        ImGui::SetKeyboardFocusHere();
    }
    ImGui::SetNextItemWidth(inputW);
    const bool enterPressed = ImGui::InputTextWithHint(
        "##explorer_search",
        "Search subgraphs, nodes, resources...",
        m_explorerSearchBuf,
        sizeof(m_explorerSearchBuf),
        ImGuiInputTextFlags_EnterReturnsTrue);

    if (m_explorerSearchBuf[0] != '\0') {
        ImGui::SameLine(0.0f, 4.0f);
        if (ui_icons::closeIconButton("##clear_explorer_search", frameH,
                                      ImGui::GetColorU32(pal.textMuted))) {
            m_explorerSearchBuf[0] = '\0';
        }
    }

    ensureExplorerCacheFresh();

    if (enterPressed) {
        if (m_cachedExplorerTree.first_match_kind == ExplorerFirstMatchKind::Subgraph) {
            focusSubgraph(m_cachedExplorerTree.first_match_id, /*zoomToFit=*/false);
        } else if (m_cachedExplorerTree.first_match_kind == ExplorerFirstMatchKind::Node) {
            focusNode(m_cachedExplorerTree.first_match_id, /*zoomToFit=*/false);
        }
    }

    ImGui::Separator();

    // Hierarchical collapsible Graph Explorer tree (§8.3)
    if (ImGui::BeginChild("##explorer_tree_scroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None)) {
        const std::unordered_set<uint64_t> selectedNodes(
            m_selectedNodeIds.begin(), m_selectedNodeIds.end());
        const std::unordered_set<uint64_t> selectedSubgraphs(
            m_selectedSubgraphIds.begin(), m_selectedSubgraphIds.end());
        drawExplorerSubgraphBranch(m_cachedExplorerTree.root, selectedNodes, selectedSubgraphs, 0);
    }
    ImGui::EndChild();
}



