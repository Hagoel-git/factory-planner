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

std::string FactoryNodeEditor::resolveSelectedPickerMachineId(const Recipe& recipe) const {
    const auto& gameData = m_graph->getGameData();
    const auto& visibility = m_graph->getEntityVisibility();

    if (m_recipeSearchState.hasTabs() && m_recipePicker.activeTabIndex >= 0) {
        const auto tabMode = m_recipeSearchState.effectiveTabMode();
        const size_t tabIdx = static_cast<size_t>(m_recipePicker.activeTabIndex);
        if (tabMode == gamedata::RecipePickerTabMode::ByMachine &&
            tabIdx < gameData.machines.size() &&
            visibility.isMachineVisible(tabIdx)) {
            const std::string& machId = gameData.machines[tabIdx].id;
            if (gameData.canMachineRunRecipe(machId, recipe.id)) {
                return machId;
            }
        } else if (tabMode == gamedata::RecipePickerTabMode::Custom &&
                   tabIdx < gameData.recipe_picker.tabs.custom_tabs.size()) {
            const auto& ctab = gameData.recipe_picker.tabs.custom_tabs[tabIdx];
            if (ctab.icon_machine.has_value()) {
                auto mit = gameData.machine_index.find(*ctab.icon_machine);
                if (mit != gameData.machine_index.end() &&
                    visibility.isMachineVisible(mit->second) &&
                    gameData.canMachineRunRecipe(*ctab.icon_machine, recipe.id)) {
                    return *ctab.icon_machine;
                }
            }
        }
    }

    // If user filtered explicitly by machine token(s) (e.g. `m:mega` or Machine quick scope)
    // and exactly one visible compatible machine matches, place with that machine.
    const auto& parsed = m_recipeSearchState.lastParsedQuery();
    std::vector<std::string_view> machineTokens;
    for (const auto& tok : parsed.tokens) {
        if (tok.field == gamedata::RecipeSearchField::Machine && !tok.text.empty()) {
            machineTokens.push_back(tok.text);
        }
    }
    if (!machineTokens.empty()) {
        std::string uniqueMatch;
        size_t matchCount = 0;
        for (const std::string& mId : recipe.compatible_machine_ids) {
            auto mit = gameData.machine_index.find(mId);
            if (mit == gameData.machine_index.end() || !visibility.isMachineVisible(mit->second)) {
                continue;
            }
            const Machine& m = gameData.machines[mit->second];
            const std::string nameLower = gamedata::RecipeSearchIndex::toAsciiLower(m.name);
            const std::string idLower = gamedata::RecipeSearchIndex::toAsciiLower(m.id);
            bool allMatch = true;
            for (std::string_view tok : machineTokens) {
                if (nameLower.find(tok) == std::string::npos && idLower.find(tok) == std::string::npos) {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch) {
                uniqueMatch = mId;
                if (++matchCount > 1) {
                    break;
                }
            }
        }
        if (matchCount == 1) {
            return uniqueMatch;
        }
    }

    return {};
}

void FactoryNodeEditor::confirmRecipeSelection(
    const Recipe& recipe,
    bool hasActiveContext,
    const std::string& portResourceKey,
    bool portIsInput) {
    const auto& gameData = m_graph->getGameData();

    if (m_recipePickerReplaceNodeId.has_value()) {
        const uint64_t targetNodeId = *m_recipePickerReplaceNodeId;
        m_recipePickerReplaceNodeId.reset();
        if (const Node* targetNode = m_graph->getNode(targetNodeId); targetNode && !targetNode->isVirtualTerminal()) {
            const std::string oldRecipeKey = targetNode->selected_recipe_key;
            const std::string selectedMachineId = resolveSelectedPickerMachineId(recipe);
            auto cmd = std::make_unique<ChangeRecipeCommand>(
                targetNodeId, oldRecipeKey, recipe.id, selectedMachineId);
            const ChangeRecipeCommand* cmdPtr = cmd.get();
            executeCommand(std::move(cmd));
            if (cmdPtr && cmdPtr->getLastResult().ok && cmdPtr->getLastResult().dropped_connections > 0) {
                const auto& rr = cmdPtr->getLastResult();
                NotificationManager::instance().addNotification(
                    "Recipe Replaced",
                    "Kept " + std::to_string(rr.preserved_connections) + " wire(s), removed " +
                        std::to_string(rr.dropped_connections) + " incompatible wire(s).",
                    NotificationType::Info,
                    4.0f);
            }
        }
        ImGui::CloseCurrentPopup();
        return;
    }

    const uint64_t fromPort = hasActiveContext ? m_selectedPortId : static_cast<uint64_t>(-1);
    ImVec2 nodePos = ed::ScreenToCanvas(m_storedPopupPosition);

    if (hasActiveContext) {
        auto& style = ImGui::GetStyle();
        const float port_h = std::max(24.0f, ImGui::GetFontSize());
        const float space_y = style.ItemSpacing.y;
        const float space_x = style.ItemSpacing.x;
        const float pad_y = ed::GetStyle().NodePadding.y;
        const float pad_x = ed::GetStyle().NodePadding.x;

        auto getColMetrics = [&](const std::vector<RecipePort>& ports, const std::string& targetKey) {
            float max_w = 0.0f;
            int count = 0;
            int target_idx = -1;

            for (const auto& p : ports) {
                std::string rKey = p.res.value_or("");
                if (rKey.empty()) continue;

                if (rKey == targetKey) target_idx = count;

                float w = 24.0f + 30.0f + space_x;
                if (SettingsManager::instance().getSettings().nodeDensity == NodeDensity::Detailed) {
                    if (const Resource* res = gameData.findResource(rKey)) {
                        w += space_x + ImGui::CalcTextSize(res->name.c_str()).x;
                    }
                }
                max_w = std::max(max_w, w);
                count++;
            }

            float h = (count > 0) ? (count * port_h + (count - 1) * space_y) : 0.0f;
            return std::make_tuple(h, max_w, target_idx);
        };

        const bool is_target_input = !portIsInput;
        auto [in_h, in_w, in_idx] = getColMetrics(recipe.in, is_target_input ? portResourceKey : "");
        auto [out_h, out_w, out_idx] = getColMetrics(recipe.out, !is_target_input ? portResourceKey : "");
        const int target_idx = is_target_input ? in_idx : out_idx;

        if (target_idx != -1) {
            const float node_h = std::max(48.0f, std::max(in_h, out_h));
            const float col_h = is_target_input ? in_h : out_h;
            const float col_offset_y = (node_h - col_h) * 0.5f;
            const float port_y_rel = pad_y + col_offset_y + target_idx * (port_h + space_y) + (port_h * 0.5f);
            nodePos.y -= port_y_rel;
            if (!is_target_input) {
                const float node_w = pad_x + in_w + space_x + 48.0f + space_x + out_w + pad_x;
                nodePos.x -= node_w;
            }
        } else {
            // Matching port comes from a profile extra_port (e.g. xout:power_out / xin:power_in).
            const float node_h = std::max(48.0f, std::max(in_h, out_h));
            nodePos.y -= pad_y + node_h * 0.5f;
            if (!is_target_input) {
                const float node_w = pad_x + in_w + space_x + 48.0f + space_x + out_w + pad_x;
                nodePos.x -= node_w;
            }
        }
    }

    std::string selectedMachineId = resolveSelectedPickerMachineId(recipe);
    if (selectedMachineId.empty() && hasActiveContext && !portResourceKey.empty()) {
        if (auto rit = gameData.recipe_index.find(recipe.id); rit != gameData.recipe_index.end()) {
            const gamedata::RecipeSearchContextKind ctxKind = portIsInput
                ? gamedata::RecipeSearchContextKind::ProducingResource
                : gamedata::RecipeSearchContextKind::ConsumingResource;
            selectedMachineId = m_recipeSearchState.findCompatibleMachineForContext(
                gameData,
                recipeSearchIndex(),
                static_cast<uint32_t>(rit->second),
                ctxKind,
                portResourceKey,
                &m_graph->getResolvedGlobals(),
                m_graph->getGlobalsRevision(),
                &m_graph->getEntityVisibility());
        }
    }
    const std::optional<ProxyPinHandleKey> proxyCtx =
        hasActiveContext ? m_recipePickerProxyContext : std::nullopt;
    m_selectedPortId = static_cast<uint64_t>(-1);
    m_recipePickerProxyContext.reset();

    if (proxyCtx.has_value()) {
        // Check if dragging from a single-stub proxy pin -> create node & replace stub atomically!
        ensureCanvasViewFresh();
        std::optional<uint64_t> singleStubId;
        if (const SubgraphCardView* card = findCachedSubgraphCardView(proxyCtx->subgraph_id)) {
            const auto& pins = proxyCtx->is_output ? card->output_pins : card->input_pins;
            for (const ProxyPinView& pin : pins) {
                if (pin.resource_key == proxyCtx->resource_key) {
                    if (!pin.has_crossing_wires && !pin.has_unwired_ports &&
                        pin.has_stub_terminals && pin.stub_terminal_ids.size() == 1) {
                        singleStubId = pin.stub_terminal_ids[0];
                    }
                    break;
                }
            }
        }
        if (singleStubId.has_value()) {
            std::vector<uint64_t> peers;
            if (const Node* stubN = m_graph->getNode(*singleStubId); stubN && stubN->isVirtualTerminal()) {
                const bool isSource = (stubN->kind == NodeKind::ResourceSource);
                const auto& pids = isSource ? stubN->output_ports : stubN->input_ports;
                if (!pids.empty()) {
                    for (const Connection* c : m_graph->getConnectionsForPort(pids.front())) {
                        if (!c || c->state == WireState::INVALID) continue;
                        peers.push_back(isSource ? c->to_port : c->from_port);
                    }
                    std::sort(peers.begin(), peers.end());
                    peers.erase(std::unique(peers.begin(), peers.end()), peers.end());
                }
            }
            auto cmd = std::make_unique<CompositeCommand>("Add Node & Replace Stub", CommandFlags{true, true});
            cmd->addCommand(std::make_unique<RemoveNodeCommand>(*singleStubId));
            const uint64_t primary = peers.empty() ? static_cast<uint64_t>(-1) : peers.front();
            std::vector<uint64_t> extra;
            if (peers.size() > 1) {
                extra.assign(peers.begin() + 1, peers.end());
            }
            cmd->addCommand(std::make_unique<AddNodeCommand>(
                recipe.name, recipe.id, primary, Vec2{nodePos.x, nodePos.y},
                selectedMachineId, m_activeSubgraphId, std::move(extra)));
            executeCommand(std::move(cmd));
            ImGui::CloseCurrentPopup();
            return;
        }

        const auto innerCands = collectCompatibleInnerPorts(
            *m_graph, proxyCtx->subgraph_id, proxyCtx->resource_key, /*wantInput=*/!proxyCtx->is_output);
        if (innerCands.size() == 1 && !innerCands[0].is_virtual_stub) {
            executeCommand(std::make_unique<AddNodeCommand>(
                recipe.name, recipe.id, innerCands[0].port_id,
                Vec2{nodePos.x, nodePos.y}, selectedMachineId, m_activeSubgraphId));
        } else if (innerCands.size() >= 1) {
            SubgraphPortChooserState st;
            st.mode = PortChooserMode::CreateRecipeNode;
            st.anchorScreenPos = m_storedPopupPosition;
            st.targetSubgraphId = proxyCtx->subgraph_id;
            st.resourceKey = proxyCtx->resource_key;
            st.wantInput = !proxyCtx->is_output;
            st.pendingNodeCanvasPos = Vec2{nodePos.x, nodePos.y};
            st.pendingRecipeName = recipe.name;
            st.pendingRecipeId = recipe.id;
            st.pendingMachineId = selectedMachineId;
            openSubgraphPortChooser(st);
        } else {
            executeCommand(std::make_unique<AddNodeCommand>(
                recipe.name, recipe.id, static_cast<uint64_t>(-1),
                Vec2{nodePos.x, nodePos.y}, selectedMachineId, m_activeSubgraphId));
        }
        ImGui::CloseCurrentPopup();
        return;
    }

    executeCommand(std::make_unique<AddNodeCommand>(
        recipe.name, recipe.id, fromPort, Vec2{nodePos.x, nodePos.y}, selectedMachineId, m_activeSubgraphId));
    ImGui::CloseCurrentPopup();
}

void FactoryNodeEditor::drawRecipePickerPopup() {
    ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 workPos = vp ? vp->WorkPos : ImVec2(0.0f, 0.0f);
    const ImVec2 workSize = vp ? vp->WorkSize : ImVec2(1280.0f, 720.0f);
    const float maxW = std::max(320.0f, workSize.x - 24.0f);
    const float maxH = std::max(260.0f, workSize.y - 24.0f);
    const float minW = std::min(640.0f, maxW);
    const float minH = std::min(380.0f, maxH);
    const ImVec2 targetSize(
        std::clamp(m_recipePicker.popupSize.x, minW, maxW),
        std::clamp(m_recipePicker.popupSize.y, minH, maxH));

    ImVec2 targetPos = m_storedPopupPosition;
    if (targetPos.x <= workPos.x && targetPos.y <= workPos.y) {
        targetPos = ImVec2(workPos.x + (workSize.x - targetSize.x) * 0.5f,
                           workPos.y + (workSize.y - targetSize.y) * 0.5f);
    }
    targetPos.x = std::clamp(targetPos.x, workPos.x + 12.0f,
                             std::max(workPos.x + 12.0f, workPos.x + workSize.x - targetSize.x - 12.0f));
    targetPos.y = std::clamp(targetPos.y, workPos.y + 12.0f,
                             std::max(workPos.y + 12.0f, workPos.y + workSize.y - targetSize.y - 12.0f));

    ImGui::SetNextWindowPos(targetPos, ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(targetSize, ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(minW, minH), ImVec2(maxW, maxH));

    const ImGuiID popupId = ImGui::GetID("Create new node");
    const ImGuiWindowFlags popupFlags =
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoNavInputs;

    if (!ImGui::BeginPopupEx(popupId, popupFlags)) {
        m_recipePickerOpen = false;
        m_recipePicker.contextDismissed = false;
        if (m_recipePicker.savedSortForPinContext) {
            m_recipePicker.sortKind = m_recipePicker.savedSortKind;
            m_recipePicker.customSortIndex = m_recipePicker.savedCustomSortIndex;
            m_recipePicker.sortDescending = m_recipePicker.savedSortDescending;
            m_recipePicker.savedSortForPinContext = false;
        }

        auto* detailContext = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(m_context);
        bool isCreatingItem = false;
        if (detailContext && detailContext->GetItemCreator().m_IsActive) {
            isCreatingItem = true;
        }
        if (!isCreatingItem) {
            m_selectedPortId = static_cast<uint64_t>(-1);
            m_recipePickerProxyContext.reset();
        }
        if (!m_openReplaceRecipePickerDeferred) {
            m_recipePickerReplaceNodeId.reset();
        }
        return;
    }

    m_recipePickerOpen = true;
    m_recipePicker.popupSize = ImGui::GetWindowSize();

    // Validate Replace Recipe target mode (M6)
    const Node* replaceTargetNode = nullptr;
    if (m_recipePickerReplaceNodeId.has_value()) {
        replaceTargetNode = m_graph->getNode(*m_recipePickerReplaceNodeId);
        if (!replaceTargetNode || replaceTargetNode->isVirtualTerminal()) {
            m_recipePickerReplaceNodeId.reset();
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
    }
    const bool isReplaceMode = (replaceTargetNode != nullptr);

    // Resolve optional pin-drag context (real/portal pin OR subgraph proxy pin) before initializing popup state.
    std::string portResourceKey;
    bool portIsInput = false;
    bool hasActiveContext = false;
    if (!isReplaceMode && !m_recipePicker.contextDismissed) {
        if (m_selectedPortId != static_cast<uint64_t>(-1)) {
            if (const Port* p = m_graph->getPort(m_selectedPortId)) {
                portResourceKey = p->resource_key;
                portIsInput = m_graph->isInputPort(m_selectedPortId);
                hasActiveContext = !portResourceKey.empty();
            }
        } else if (m_recipePickerProxyContext.has_value()) {
            portResourceKey = m_recipePickerProxyContext->resource_key;
            portIsInput = !m_recipePickerProxyContext->is_output;
            hasActiveContext = !portResourceKey.empty();
        }
    }

    if (ImGui::IsWindowAppearing()) {
        m_recipePicker.searchBuffer[0] = '\0';
        m_recipePicker.quickScope = gamedata::RecipeSearchScope::Any;
        m_recipePicker.activeTabIndex = -1;
        m_recipePicker.enumFilters.clear();
        m_recipePicker.tristateFilters.clear();
        m_recipePicker.rangeFilters.clear();
        m_recipePicker.rangeTextBufs.clear();
        m_recipePicker.highlightRow = 0;
        m_recipePicker.scrollToHighlight = false;
        m_recipePicker.scrollToActiveTab = false;
        m_recipePicker.focusSearchNextFrame = true;
        if (hasActiveContext) {
            if (!m_recipePicker.savedSortForPinContext) {
                m_recipePicker.savedSortKind = m_recipePicker.sortKind;
                m_recipePicker.savedCustomSortIndex = m_recipePicker.customSortIndex;
                m_recipePicker.savedSortDescending = m_recipePicker.sortDescending;
                m_recipePicker.savedSortForPinContext = true;
            }
            m_recipePicker.sortKind = gamedata::RecipePickerSortKind::Quantity;
            m_recipePicker.customSortIndex = -1;
            m_recipePicker.sortDescending = true;
        } else {
            if (m_recipePicker.savedSortForPinContext) {
                m_recipePicker.sortKind = m_recipePicker.savedSortKind;
                m_recipePicker.customSortIndex = m_recipePicker.savedCustomSortIndex;
                m_recipePicker.sortDescending = m_recipePicker.savedSortDescending;
                m_recipePicker.savedSortForPinContext = false;
            }
            if (m_recipePicker.sortKind == gamedata::RecipePickerSortKind::Quantity) {
                m_recipePicker.sortKind = gamedata::RecipePickerSortKind::Relevance;
                m_recipePicker.sortDescending = false;
            }
        }
        m_recipeSearchState.reset();
    }

    const auto& gameData = m_graph->getGameData();
    const auto& visibility = m_graph->getEntityVisibility();
    const auto& resolvedGlobals = m_graph->getResolvedGlobals();
    const uint64_t globalsRevision = m_graph->getGlobalsRevision();
    const bool isDark = SettingsManager::instance().getSettings().themeName == "Dark";

    // Theme-aware chip/badge colors
    const ImU32 colTextPrimary  = ImGui::GetColorU32(ImGuiCol_Text);
    const ImU32 colTextMuted    = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const ImU32 colChipBg       = isDark ? IM_COL32(46, 50, 58, 220) : IM_COL32(232, 236, 242, 240);
    const ImU32 colChipBorder   = isDark ? IM_COL32(72, 78, 90, 200) : IM_COL32(190, 198, 210, 220);
    const ImU32 colSetupBg      = isDark ? IM_COL32(48, 44, 62, 210) : IM_COL32(236, 232, 248, 230);
    const ImU32 colSetupBorder  = isDark ? IM_COL32(130, 110, 190, 210) : IM_COL32(138, 114, 196, 210);
    const ImU32 colMetaBg       = isDark ? IM_COL32(36, 62, 92, 220) : IM_COL32(216, 234, 252, 240);
    const ImU32 colMetaBorder   = isDark ? IM_COL32(70, 128, 192, 200) : IM_COL32(120, 170, 224, 220);
    const ImU32 colMetaText     = isDark ? IM_COL32(172, 214, 255, 255) : IM_COL32(20, 72, 130, 255);
    const ImU32 colChanceText   = isDark ? IM_COL32(230, 182, 96, 255) : IM_COL32(158, 96, 0, 255);
    const ImU32 colDivider      = isDark ? IM_COL32(84, 88, 98, 180) : IM_COL32(180, 186, 196, 200);
    const ImU32 colRowAccent    = isDark ? IM_COL32(55, 148, 255, 255) : IM_COL32(0, 102, 184, 255);
    const ImVec4 colActivePill  = isDark ? ImVec4(0.18f, 0.44f, 0.72f, 0.90f) : ImVec4(0.14f, 0.48f, 0.82f, 0.90f);
    const ImVec4 colActiveText  = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
    const ImVec4 colWarnPill    = isDark ? ImVec4(0.62f, 0.34f, 0.14f, 0.90f) : ImVec4(0.84f, 0.46f, 0.12f, 0.90f);

    const float fontSize = ImGui::GetFontSize();
    const float lineH = ImGui::GetTextLineHeight();
    const float frameH = ImGui::GetFrameHeight();

    auto syncSearchState = [&]() -> bool {
        const gamedata::RecipeSearchContextKind kind = (!hasActiveContext || m_recipePicker.contextDismissed)
            ? gamedata::RecipeSearchContextKind::All
            : (portIsInput ? gamedata::RecipeSearchContextKind::ProducingResource
                           : gamedata::RecipeSearchContextKind::ConsumingResource);
        gamedata::RecipePickerRequest req;
        req.raw_query = m_recipePicker.searchBuffer;
        req.quick_scope = m_recipePicker.quickScope;
        req.context_kind = kind;
        req.context_resource_id = portResourceKey;
        req.visibility = &visibility;
        req.globals = &resolvedGlobals;
        req.globals_revision = globalsRevision;
        req.active_tab_index = m_recipePicker.activeTabIndex;
        req.enum_filters = m_recipePicker.enumFilters;
        req.tristate_filters = m_recipePicker.tristateFilters;
        req.range_filters = m_recipePicker.rangeFilters;
        req.sort_kind = m_recipePicker.sortKind;
        req.custom_sort_index = m_recipePicker.customSortIndex;
        req.sort_descending = m_recipePicker.sortDescending;
        return m_recipeSearchState.update(gameData, recipeSearchIndex(), req);
    };

    // Keep match count accurate on frame 1 (no 1-frame 0/N flash).
    bool filterChanged = syncSearchState();

    const bool hasPackTabs = gameData.hasRecipePickerTabs();
    const bool showRail = hasPackTabs && !m_recipePicker.railCollapsed;

    bool anyInnerPopupOpen = false;
    bool rangeInputActive = false;
    bool searchInputActive = false;
    bool searchEnterPressed = false;
    std::string hoveredTooltip;

    // ------------------------------------------------------------------------
    // Optional Replace Recipe Banner (M6)
    // ------------------------------------------------------------------------
    if (isReplaceMode) {
        ImGui::PushStyleColor(ImGuiCol_Text, colActiveText);
        const ImVec2 bMin = ImGui::GetCursorScreenPos();
        const float bW = ImGui::GetContentRegionAvail().x;
        const float bH = lineH + 10.0f;
        ImGui::GetWindowDrawList()->AddRectFilled(
            bMin, ImVec2(bMin.x + bW, bMin.y + bH),
            ImGui::GetColorU32(colActivePill), 4.0f);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 5.0f);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 8.0f);
        std::string bannerTxt = "Replacing recipe for: " + replaceTargetNode->name;
        if (replaceTargetNode->is_unresolved && !replaceTargetNode->selected_recipe_key.empty()) {
            bannerTxt += "  (missing: " + replaceTargetNode->selected_recipe_key + ")";
        }
        ImGui::TextUnformatted(bannerTxt.c_str());
        ImGui::PopStyleColor();
        ImGui::SetCursorScreenPos(ImVec2(bMin.x, bMin.y + bH + 4.0f));
    }

    // ------------------------------------------------------------------------
    // Zone 1A: Top Search Row
    // ------------------------------------------------------------------------
    {
        if (hasPackTabs) {
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            const ImVec2 btnSize(frameH, frameH);
            if (ImGui::Button("##toggle_rail", btnSize)) {
                m_recipePicker.railCollapsed = !m_recipePicker.railCollapsed;
                m_recipePicker.focusSearchNextFrame = true;
            }
            ImGui::PopItemFlag();
            const ImVec2 rMin = ImGui::GetItemRectMin();
            const ImVec2 rMax = ImGui::GetItemRectMax();
            drawVectorChevron(
                ImGui::GetWindowDrawList(),
                ImVec2((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f),
                4.5f, m_recipePicker.railCollapsed, colTextPrimary);
            if (ImGui::IsItemHovered()) {
                hoveredTooltip = m_recipePicker.railCollapsed
                    ? "Show Machine / Category Rail"
                    : "Collapse Machine / Category Rail";
            }
            ImGui::SameLine();
        }

        // Precompute right-side badge width so search box stretches cleanly
        const size_t totalVisibleRecipes = recipeSearchIndex().recipeCount();
        const size_t curMatchCount = m_recipeSearchState.results().size();
        const std::string countText =
            gamedata::formatWaivedCountWithCommas(curMatchCount) + " / " +
            gamedata::formatWaivedCountWithCommas(totalVisibleRecipes);
        const float countW = ImGui::CalcTextSize(countText.c_str()).x + 12.0f;
        const bool hasSearchText = (m_recipePicker.searchBuffer[0] != '\0');
        const float clearBtnW = hasSearchText ? (frameH + ImGui::GetStyle().ItemSpacing.x) : 0.0f;

        float contextChipW = 0.0f;
        std::string contextChipLabel;
        const Resource* contextRes = nullptr;
        const char* kNewSubgraphBtnLabel = "+ Subgraph";
        const float newSgBtnW = (!hasActiveContext && !isReplaceMode)
            ? (ImGui::CalcTextSize(kNewSubgraphBtnLabel).x + ImGui::GetStyle().FramePadding.x * 2.0f + ImGui::GetStyle().ItemSpacing.x)
            : 0.0f;
        if (hasActiveContext) {
            contextRes = gameData.findResource(portResourceKey);
            const std::string resName = contextRes ? contextRes->name : portResourceKey;
            contextChipLabel = (portIsInput ? "Output: " : "Input: ") + resName;
            contextChipW = ImGui::CalcTextSize(contextChipLabel.c_str()).x + fontSize + 32.0f + ImGui::GetStyle().ItemSpacing.x;
        }

        const float searchW = std::max(
            140.0f,
            ImGui::GetContentRegionAvail().x - clearBtnW - contextChipW - newSgBtnW - countW - ImGui::GetStyle().ItemSpacing.x);

        if (m_recipePicker.focusSearchNextFrame) {
            ImGui::SetKeyboardFocusHere();
            m_recipePicker.focusSearchNextFrame = false;
        }
        ImGui::SetNextItemWidth(searchW);
        // CallbackHistory + CallbackCompletion prevent InputText from yielding focus on Up/Down/Tab.
        const ImGuiInputTextFlags searchFlags =
            ImGuiInputTextFlags_EnterReturnsTrue |
            ImGuiInputTextFlags_CallbackHistory |
            ImGuiInputTextFlags_CallbackCompletion;
        auto noopSearchCallback = +[](ImGuiInputTextCallbackData*) -> int { return 0; };
        searchEnterPressed = ImGui::InputTextWithHint(
            "##recipe_search",
            "Search recipes... (in: out: m: cat: setup:)",
            m_recipePicker.searchBuffer,
            sizeof(m_recipePicker.searchBuffer),
            searchFlags,
            noopSearchCallback);
        searchInputActive = ImGui::IsItemActive();

        if (hasSearchText) {
            ImGui::SameLine();
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            if (ImGui::Button("##clear_recipe_search", ImVec2(frameH, frameH))) {
                m_recipePicker.searchBuffer[0] = '\0';
                m_recipePicker.focusSearchNextFrame = true;
            }
            ImGui::PopItemFlag();
            const ImVec2 cMin = ImGui::GetItemRectMin();
            const ImVec2 cMax = ImGui::GetItemRectMax();
            drawVectorCloseCross(
                ImGui::GetWindowDrawList(),
                ImVec2((cMin.x + cMax.x) * 0.5f, (cMin.y + cMax.y) * 0.5f),
                4.0f, colTextPrimary);
            if (ImGui::IsItemHovered()) {
                hoveredTooltip = "Clear search query";
            }
        }

        if (hasActiveContext) {
            ImGui::SameLine();
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            ImGui::PushStyleColor(ImGuiCol_Button, colActivePill);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(colActivePill.x * 1.12f, colActivePill.y * 1.12f, colActivePill.z * 1.12f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, colActiveText);
            const float chipTotalW = contextChipW - ImGui::GetStyle().ItemSpacing.x;
            if (ImGui::Button("##context_chip", ImVec2(chipTotalW, frameH))) {
                m_recipePicker.contextDismissed = true;
                hasActiveContext = false;
                if (m_recipePicker.sortKind == gamedata::RecipePickerSortKind::Quantity) {
                    if (m_recipePicker.savedSortForPinContext) {
                        m_recipePicker.sortKind = m_recipePicker.savedSortKind;
                        m_recipePicker.customSortIndex = m_recipePicker.savedCustomSortIndex;
                        m_recipePicker.sortDescending = m_recipePicker.savedSortDescending;
                    } else {
                        m_recipePicker.sortKind = gamedata::RecipePickerSortKind::Relevance;
                        m_recipePicker.customSortIndex = -1;
                        m_recipePicker.sortDescending = false;
                    }
                }
                m_recipePicker.savedSortForPinContext = false;
                m_recipePicker.focusSearchNextFrame = true;
            }
            const ImVec2 rMin = ImGui::GetItemRectMin();
            const ImVec2 rMax = ImGui::GetItemRectMax();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            float cx = rMin.x + 6.0f;
            const float cy = (rMin.y + rMax.y) * 0.5f;
            if (contextRes) {
                ImTextureID resTex = IconCache::instance().getResourceIcon(m_iconPackageId, *contextRes);
                dl->AddImage(resTex, ImVec2(cx, cy - fontSize * 0.5f), ImVec2(cx + fontSize, cy + fontSize * 0.5f));
                cx += fontSize + 4.0f;
            }
            dl->AddText(ImVec2(cx, cy - lineH * 0.5f), IM_COL32(255, 255, 255, 255), contextChipLabel.c_str());
            drawVectorCloseCross(dl, ImVec2(rMax.x - 10.0f, cy), 3.6f, IM_COL32(255, 255, 255, 235));
            ImGui::PopStyleColor(3);
            ImGui::PopItemFlag();
            if (ImGui::IsItemHovered()) {
                hoveredTooltip = "Filtering by dragged pin resource. Click to clear and browse all recipes.";
            }
        } else if (!isReplaceMode) {
            ImGui::SameLine();
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            if (ImGui::Button(kNewSubgraphBtnLabel, ImVec2(0.0f, frameH))) {
                const ImVec2 dropCanvas = ed::ScreenToCanvas(m_storedPopupPosition);
                createEmptySubgraphAt(Vec2{dropCanvas.x, dropCanvas.y});
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopItemFlag();
            if (ImGui::IsItemHovered()) {
                hoveredTooltip = "Create an empty Subgraph container at this canvas location";
            }
        }

        ImGui::SameLine();
        const float remX = ImGui::GetContentRegionAvail().x;
        const float txtW = ImGui::CalcTextSize(countText.c_str()).x;
        if (remX > txtW) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + remX - txtW);
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", countText.c_str());
    }

    // ------------------------------------------------------------------------
    // Zone 1B: Quick Scope Chips + Pack Filters + Sort Bar
    // ------------------------------------------------------------------------
    {
        auto drawScopeChip = [&](const char* label, gamedata::RecipeSearchScope scope, bool isFirst) {
            const bool active = (m_recipePicker.quickScope == scope);
            if (!isFirst) ImGui::SameLine(0.0f, 4.0f);
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, colActivePill);
                ImGui::PushStyleColor(ImGuiCol_Text, colActiveText);
            }
            if (ImGui::SmallButton(label)) {
                m_recipePicker.quickScope = scope;
                m_recipePicker.focusSearchNextFrame = true;
            }
            if (active) {
                ImGui::PopStyleColor(2);
            }
            ImGui::PopItemFlag();
        };
        drawScopeChip("Any##scope_any", gamedata::RecipeSearchScope::Any, true);
        drawScopeChip("Input##scope_in", gamedata::RecipeSearchScope::Input, false);
        drawScopeChip("Output##scope_out", gamedata::RecipeSearchScope::Output, false);
        drawScopeChip("Machine##scope_mach", gamedata::RecipeSearchScope::Machine, false);

        // Pack-defined filters
        for (size_t fi = 0; fi < gameData.recipe_picker.filters.size(); ++fi) {
            const auto& fdef = gameData.recipe_picker.filters[fi];
            ImGui::PushID(static_cast<int>(fi));
            ImGui::SameLine(0.0f, 8.0f);

            if (fdef.type == gamedata::RecipePickerFilterType::Enum) {
                const gamedata::OptionSet* oset = gameData.findOptionSet(fdef.option_set);
                std::string& selectedKey = m_recipePicker.enumFilters[fdef.id];
                std::string preview = fdef.label + ": ";
                if (selectedKey.empty()) {
                    preview += "Any";
                } else if (oset) {
                    if (const auto* opt = oset->findOption(selectedKey)) {
                        preview += opt->label.empty() ? opt->key : opt->label;
                    } else {
                        preview += selectedKey;
                    }
                } else {
                    preview += selectedKey;
                }
                const float comboW = std::clamp(ImGui::CalcTextSize(preview.c_str()).x + 34.0f, 96.0f, 170.0f);
                ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
                ImGui::SetNextItemWidth(comboW);
                if (ImGui::BeginCombo("##enum_filter", preview.c_str())) {
                    anyInnerPopupOpen = true;
                    if (fdef.allow_none) {
                        const bool isSel = selectedKey.empty();
                        if (ImGui::Selectable("Any", isSel)) {
                            selectedKey.clear();
                            m_recipePicker.focusSearchNextFrame = true;
                        }
                        if (isSel) ImGui::SetItemDefaultFocus();
                    }
                    if (oset) {
                        for (const auto& opt : oset->options) {
                            const bool isSel = (selectedKey == opt.key);
                            ImGui::PushID(opt.key.c_str());
                            if (!opt.badge_color.empty()) {
                                const ImU32 dotCol = parseHexColorU32(opt.badge_color, colTextPrimary);
                                const ImVec2 p = ImGui::GetCursorScreenPos();
                                ImGui::GetWindowDrawList()->AddCircleFilled(
                                    ImVec2(p.x + 5.0f, p.y + lineH * 0.5f), 4.0f, dotCol);
                                ImGui::Dummy(ImVec2(12.0f, lineH));
                                ImGui::SameLine(0.0f, 4.0f);
                            }
                            const std::string& optLabel = opt.label.empty() ? opt.key : opt.label;
                            if (ImGui::Selectable(optLabel.c_str(), isSel)) {
                                selectedKey = opt.key;
                                m_recipePicker.focusSearchNextFrame = true;
                            }
                            if (isSel) ImGui::SetItemDefaultFocus();
                            ImGui::PopID();
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::PopItemFlag();
            } else if (fdef.type == gamedata::RecipePickerFilterType::Tristate) {
                auto& state = m_recipePicker.tristateFilters[fdef.id];
                std::string btnLabel = fdef.label;
                int pushedColors = 0;
                ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
                if (state == gamedata::RecipePickerTristate::Yes) {
                    btnLabel += ": Yes";
                    ImGui::PushStyleColor(ImGuiCol_Button, colActivePill);
                    ImGui::PushStyleColor(ImGuiCol_Text, colActiveText);
                    pushedColors = 2;
                } else if (state == gamedata::RecipePickerTristate::No) {
                    btnLabel += ": No";
                    ImGui::PushStyleColor(ImGuiCol_Button, colWarnPill);
                    ImGui::PushStyleColor(ImGuiCol_Text, colActiveText);
                    pushedColors = 2;
                } else {
                    btnLabel += ": Any";
                }
                if (ImGui::SmallButton(btnLabel.c_str())) {
                    if (state == gamedata::RecipePickerTristate::Any) state = gamedata::RecipePickerTristate::Yes;
                    else if (state == gamedata::RecipePickerTristate::Yes) state = gamedata::RecipePickerTristate::No;
                    else state = gamedata::RecipePickerTristate::Any;
                    m_recipePicker.focusSearchNextFrame = true;
                }
                if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                    state = gamedata::RecipePickerTristate::Any;
                    m_recipePicker.focusSearchNextFrame = true;
                }
                if (pushedColors > 0) {
                    ImGui::PopStyleColor(pushedColors);
                }
                ImGui::PopItemFlag();
                if (ImGui::IsItemHovered()) {
                    hoveredTooltip = fdef.label + " filter (click to cycle Any / Yes / No, right-click to reset)";
                }
            } else if (fdef.type == gamedata::RecipePickerFilterType::Range) {
                auto& bufs = m_recipePicker.rangeTextBufs[fdef.id];
                auto& rng = m_recipePicker.rangeFilters[fdef.id];
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("%s:", fdef.label.c_str());
                ImGui::SameLine(0.0f, 3.0f);

                char minBuf[32] = {};
                std::snprintf(minBuf, sizeof(minBuf), "%s", bufs.first.c_str());
                ImGui::SetNextItemWidth(52.0f);
                if (ImGui::InputTextWithHint("##rmin", "Min", minBuf, sizeof(minBuf))) {
                    bufs.first = minBuf;
                    rng.min_val = parseOptionalFiniteDouble(bufs.first);
                }
                if (ImGui::IsItemActive()) {
                    rangeInputActive = true;
                }

                ImGui::SameLine(0.0f, 2.0f);
                ImGui::TextDisabled("-");
                ImGui::SameLine(0.0f, 2.0f);

                char maxBuf[32] = {};
                std::snprintf(maxBuf, sizeof(maxBuf), "%s", bufs.second.c_str());
                ImGui::SetNextItemWidth(52.0f);
                if (ImGui::InputTextWithHint("##rmax", "Max", maxBuf, sizeof(maxBuf))) {
                    bufs.second = maxBuf;
                    rng.max_val = parseOptionalFiniteDouble(bufs.second);
                }
                if (ImGui::IsItemActive()) {
                    rangeInputActive = true;
                }

                if (!fdef.unit.empty()) {
                    ImGui::SameLine(0.0f, 3.0f);
                    ImGui::TextDisabled("%s", fdef.unit.c_str());
                }
            }
            ImGui::PopID();
        }

        // Determine if any non-default filter/scope/tab is active
        bool anyFilterActive = (m_recipePicker.quickScope != gamedata::RecipeSearchScope::Any) ||
                               (m_recipePicker.activeTabIndex >= 0);
        if (!anyFilterActive) {
            for (const auto& [_, v] : m_recipePicker.enumFilters) {
                if (!v.empty()) { anyFilterActive = true; break; }
            }
        }
        if (!anyFilterActive) {
            for (const auto& [_, v] : m_recipePicker.tristateFilters) {
                if (v != gamedata::RecipePickerTristate::Any) { anyFilterActive = true; break; }
            }
        }
        if (!anyFilterActive) {
            for (const auto& [_, v] : m_recipePicker.rangeFilters) {
                if (v.active()) { anyFilterActive = true; break; }
            }
        }

        if (anyFilterActive) {
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            if (ImGui::SmallButton("Reset##reset_picker_filters")) {
                m_recipePicker.quickScope = gamedata::RecipeSearchScope::Any;
                m_recipePicker.activeTabIndex = -1;
                m_recipePicker.enumFilters.clear();
                m_recipePicker.tristateFilters.clear();
                m_recipePicker.rangeFilters.clear();
                m_recipePicker.rangeTextBufs.clear();
                m_recipePicker.focusSearchNextFrame = true;
            }
            ImGui::PopItemFlag();
        }

        // Right-aligned Sort selector + Asc/Desc button
        std::string sortLabel = "Relevance";
        switch (m_recipePicker.sortKind) {
            case gamedata::RecipePickerSortKind::Relevance: sortLabel = "Relevance"; break;
            case gamedata::RecipePickerSortKind::Quantity:  sortLabel = "Quantity"; break;
            case gamedata::RecipePickerSortKind::Name:      sortLabel = "Name"; break;
            case gamedata::RecipePickerSortKind::CraftTime: sortLabel = "Craft Time"; break;
            case gamedata::RecipePickerSortKind::Inputs:    sortLabel = "Inputs"; break;
            case gamedata::RecipePickerSortKind::Custom:
                if (m_recipePicker.customSortIndex >= 0 &&
                    static_cast<size_t>(m_recipePicker.customSortIndex) < gameData.recipe_picker.sorts.size()) {
                    sortLabel = gameData.recipe_picker.sorts[static_cast<size_t>(m_recipePicker.customSortIndex)].label;
                }
                break;
        }

        const bool showDirToggle = (m_recipePicker.sortKind != gamedata::RecipePickerSortKind::Relevance);
        const float sortComboW = 112.0f;
        const float sortBlockW = ImGui::CalcTextSize("Sort:").x + 6.0f + sortComboW +
                                 (showDirToggle ? (frameH + 4.0f) : 0.0f);
        const float availForSort = ImGui::GetContentRegionAvail().x;
        if (availForSort > sortBlockW + 10.0f) {
            ImGui::SameLine(ImGui::GetCursorPosX() + availForSort - sortBlockW);
        } else {
            ImGui::SameLine(0.0f, 8.0f);
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Sort:");
        ImGui::SameLine(0.0f, 4.0f);
        ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
        ImGui::SetNextItemWidth(sortComboW);
        if (ImGui::BeginCombo("##recipe_sort", sortLabel.c_str())) {
            anyInnerPopupOpen = true;
            auto sortItem = [&](const char* lbl, gamedata::RecipePickerSortKind kind, int customIdx) {
                const bool sel = (m_recipePicker.sortKind == kind) &&
                                 (kind != gamedata::RecipePickerSortKind::Custom || m_recipePicker.customSortIndex == customIdx);
                if (ImGui::Selectable(lbl, sel)) {
                    const bool switchingToQuantity =
                        (kind == gamedata::RecipePickerSortKind::Quantity &&
                         m_recipePicker.sortKind != gamedata::RecipePickerSortKind::Quantity);
                    m_recipePicker.sortKind = kind;
                    m_recipePicker.customSortIndex = customIdx;
                    if (switchingToQuantity) {
                        m_recipePicker.sortDescending = true;
                    }
                    m_recipePicker.focusSearchNextFrame = true;
                }
                if (sel) ImGui::SetItemDefaultFocus();
            };
            if (hasActiveContext) {
                sortItem("Quantity", gamedata::RecipePickerSortKind::Quantity, -1);
            }
            sortItem("Relevance", gamedata::RecipePickerSortKind::Relevance, -1);
            sortItem("Name", gamedata::RecipePickerSortKind::Name, -1);
            sortItem("Craft Time", gamedata::RecipePickerSortKind::CraftTime, -1);
            sortItem("Inputs", gamedata::RecipePickerSortKind::Inputs, -1);
            if (!gameData.recipe_picker.sorts.empty()) {
                ImGui::Separator();
                for (size_t si = 0; si < gameData.recipe_picker.sorts.size(); ++si) {
                    const auto& sdef = gameData.recipe_picker.sorts[si];
                    ImGui::PushID(static_cast<int>(si));
                    sortItem(sdef.label.c_str(), gamedata::RecipePickerSortKind::Custom, static_cast<int>(si));
                    ImGui::PopID();
                }
            }
            ImGui::EndCombo();
        }
        if (showDirToggle) {
            ImGui::SameLine(0.0f, 4.0f);
            if (ImGui::Button("##sort_dir", ImVec2(frameH, frameH))) {
                m_recipePicker.sortDescending = !m_recipePicker.sortDescending;
                m_recipePicker.focusSearchNextFrame = true;
            }
            const ImVec2 dMin = ImGui::GetItemRectMin();
            const ImVec2 dMax = ImGui::GetItemRectMax();
            drawVectorSortArrow(
                ImGui::GetWindowDrawList(),
                ImVec2((dMin.x + dMax.x) * 0.5f, (dMin.y + dMax.y) * 0.5f),
                4.5f, m_recipePicker.sortDescending, colTextPrimary);
            if (ImGui::IsItemHovered()) {
                hoveredTooltip = m_recipePicker.sortDescending
                    ? "Sort order: Descending (click for Ascending)"
                    : "Sort order: Ascending (click for Descending)";
            }
        }
        ImGui::PopItemFlag();
    }

    ImGui::Separator();

    // ------------------------------------------------------------------------
    // Update Headless Search State after any query/filter/sort edits this frame
    // ------------------------------------------------------------------------
    if (m_recipePicker.contextDismissed) {
        hasActiveContext = false;
    }
    filterChanged = syncSearchState() || filterChanged;

    // Build visible rail entries (auto-hides 0-match tabs whenever filtering is active)
    struct RailEntry {
        int tabIndex = -1; // -1 = All
        std::string label;
        std::string iconMachineId;
        size_t count = 0;
    };
    std::vector<RailEntry> railEntries;
    bool hasAnyPackFilterActive = false;
    for (const auto& [_, v] : m_recipePicker.enumFilters) {
        if (!v.empty()) { hasAnyPackFilterActive = true; break; }
    }
    if (!hasAnyPackFilterActive) {
        for (const auto& [_, v] : m_recipePicker.tristateFilters) {
            if (v != gamedata::RecipePickerTristate::Any) { hasAnyPackFilterActive = true; break; }
        }
    }
    if (!hasAnyPackFilterActive) {
        for (const auto& [_, v] : m_recipePicker.rangeFilters) {
            if (v.active()) { hasAnyPackFilterActive = true; break; }
        }
    }
    const bool isFilteringForTabs =
        !m_recipeSearchState.lastParsedQuery().empty() || hasActiveContext || hasAnyPackFilterActive;

    if (showRail) {
        const auto& tabCounts = m_recipeSearchState.tabCounts();
        const auto tabMode = m_recipeSearchState.effectiveTabMode();
        railEntries.reserve(tabCounts.size() + 1);
        railEntries.push_back(RailEntry{-1, "All", {}, m_recipeSearchState.preTabMatchCount()});

        for (size_t ti = 0; ti < tabCounts.size(); ++ti) {
            if (tabMode == gamedata::RecipePickerTabMode::ByMachine &&
                !visibility.isMachineVisible(ti)) {
                continue;
            }
            const size_t cnt = tabCounts[ti];
            const int tabIdxInt = static_cast<int>(ti);
            if (isFilteringForTabs && cnt == 0 && tabIdxInt != m_recipePicker.activeTabIndex) {
                continue;
            }
            RailEntry entry;
            entry.tabIndex = tabIdxInt;
            entry.count = cnt;
            if (tabMode == gamedata::RecipePickerTabMode::ByMachine) {
                entry.label = gameData.machines[ti].name;
                entry.iconMachineId = gameData.machines[ti].id;
            } else if (tabMode == gamedata::RecipePickerTabMode::ByCategory) {
                entry.label = recipeSearchIndex().categories()[ti];
                entry.iconMachineId = recipeSearchIndex().categoryIconMachineId(ti);
            } else {
                const auto& ctab = gameData.recipe_picker.tabs.custom_tabs[ti];
                entry.label = ctab.label;
                if (ctab.icon_machine.has_value()) {
                    entry.iconMachineId = *ctab.icon_machine;
                }
            }
            railEntries.push_back(std::move(entry));
        }
    }

    // ------------------------------------------------------------------------
    // Unified Keyboard Navigation (NoNavInputs keeps ImGui Nav out of the way):
    //   Up/Down/PageUp/PageDown -> always move recipe highlight & scroll table
    //   Tab / Shift+Tab         -> cycle visible Machine/Category tab directly
    //   Enter                   -> confirm highlighted recipe (with selected machine)
    //   Esc                     -> close popup cleanly
    // ------------------------------------------------------------------------
    std::optional<uint32_t> confirmedRecipeIdx;
    if (!anyInnerPopupOpen) {
        const ImGuiIO& io = ImGui::GetIO();
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        } else if (!rangeInputActive) {
            if (ImGui::IsKeyPressed(ImGuiKey_Tab, true) && !io.KeyCtrl && !io.KeyAlt &&
                showRail && railEntries.size() > 1) {
                size_t curRailPos = 0;
                for (size_t ri = 0; ri < railEntries.size(); ++ri) {
                    if (railEntries[ri].tabIndex == m_recipePicker.activeTabIndex) {
                        curRailPos = ri;
                        break;
                    }
                }
                const size_t nextRailPos = io.KeyShift
                    ? ((curRailPos + railEntries.size() - 1) % railEntries.size())
                    : ((curRailPos + 1) % railEntries.size());
                m_recipePicker.activeTabIndex = railEntries[nextRailPos].tabIndex;
                m_recipePicker.scrollToActiveTab = true;
                if (!searchInputActive) {
                    m_recipePicker.focusSearchNextFrame = true;
                }
                filterChanged = syncSearchState() || filterChanged;
            }

            const int curCountInt = static_cast<int>(m_recipeSearchState.results().size());
            if (filterChanged) {
                m_recipePicker.highlightRow = 0;
                m_recipePicker.scrollToHighlight = true;
            }
            if (curCountInt == 0) {
                m_recipePicker.highlightRow = 0;
            } else {
                m_recipePicker.highlightRow = std::clamp(m_recipePicker.highlightRow, 0, curCountInt - 1);
            }

            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, true)) {
                m_recipePicker.highlightRow = gamedata::stepRecipePickerHighlight(
                    m_recipePicker.highlightRow, curCountInt, +1);
                m_recipePicker.scrollToHighlight = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, true)) {
                m_recipePicker.highlightRow = gamedata::stepRecipePickerHighlight(
                    m_recipePicker.highlightRow, curCountInt, -1);
                m_recipePicker.scrollToHighlight = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_PageDown, true)) {
                m_recipePicker.highlightRow = gamedata::stepRecipePickerHighlight(
                    m_recipePicker.highlightRow, curCountInt, +std::max(1, m_recipePicker.lastVisibleRowCount));
                m_recipePicker.scrollToHighlight = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_PageUp, true)) {
                m_recipePicker.highlightRow = gamedata::stepRecipePickerHighlight(
                    m_recipePicker.highlightRow, curCountInt, -std::max(1, m_recipePicker.lastVisibleRowCount));
                m_recipePicker.scrollToHighlight = true;
            } else if (curCountInt > 0 &&
                       (searchEnterPressed ||
                        ImGui::IsKeyPressed(ImGuiKey_Enter) ||
                        ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
                confirmedRecipeIdx = m_recipeSearchState.results()[static_cast<size_t>(m_recipePicker.highlightRow)];
            }
        }
    }

    const auto& matchingIndices = m_recipeSearchState.results();
    int matchCountInt = static_cast<int>(matchingIndices.size());
    if (filterChanged && (anyInnerPopupOpen || rangeInputActive)) {
        m_recipePicker.highlightRow = 0;
        m_recipePicker.scrollToHighlight = true;
    }
    if (matchCountInt == 0) {
        m_recipePicker.highlightRow = 0;
    } else {
        m_recipePicker.highlightRow = std::clamp(m_recipePicker.highlightRow, 0, matchCountInt - 1);
    }

    // ------------------------------------------------------------------------
    // Zone 2: Left Vertical Scrollable Tab Rail (Clipped)
    // ------------------------------------------------------------------------
    if (showRail) {
        bool tabClicked = false;
        const float railWidth = std::clamp(ImGui::GetContentRegionAvail().x * 0.23f, 185.0f, 220.0f);
        if (ImGui::BeginChild("##RecipeTabRail", ImVec2(railWidth, 0.0f),
                              ImGuiChildFlags_Borders, ImGuiWindowFlags_NoNavInputs)) {
            const float tabRowH = std::max(24.0f, fontSize + 8.0f);
            const float tabIconSize = std::min(18.0f, fontSize + 2.0f);

            if (m_recipePicker.scrollToActiveTab) {
                for (size_t ri = 0; ri < railEntries.size(); ++ri) {
                    if (railEntries[ri].tabIndex == m_recipePicker.activeTabIndex) {
                        const float scrollY = ImGui::GetScrollY();
                        const float viewH = std::max(tabRowH, ImGui::GetWindowHeight());
                        const float targetTop = static_cast<float>(ri) * tabRowH;
                        const float targetBottom = targetTop + tabRowH;
                        if (targetTop < scrollY) {
                            ImGui::SetScrollY(targetTop);
                        } else if (targetBottom > scrollY + viewH) {
                            ImGui::SetScrollY(std::max(0.0f, targetBottom - viewH));
                        }
                        break;
                    }
                }
                m_recipePicker.scrollToActiveTab = false;
            }

            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            ImGuiListClipper railClipper;
            railClipper.Begin(static_cast<int>(railEntries.size()), tabRowH);
            while (railClipper.Step()) {
                for (int ri = railClipper.DisplayStart; ri < railClipper.DisplayEnd; ++ri) {
                    const RailEntry& entry = railEntries[static_cast<size_t>(ri)];
                    const bool isSelected = (entry.tabIndex == m_recipePicker.activeTabIndex);
                    ImGui::PushID(entry.tabIndex + 2);
                    const ImVec2 rowStart = ImGui::GetCursorScreenPos();
                    const float availW = ImGui::GetContentRegionAvail().x;
                    if (ImGui::Selectable("##tab_row", isSelected, ImGuiSelectableFlags_None, ImVec2(availW, tabRowH))) {
                        if (m_recipePicker.activeTabIndex != entry.tabIndex) {
                            m_recipePicker.activeTabIndex = entry.tabIndex;
                            tabClicked = true;
                        }
                        m_recipePicker.focusSearchNextFrame = true;
                    }
                    const bool hovered = ImGui::IsItemHovered();
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    const float midY = rowStart.y + tabRowH * 0.5f;
                    float x = rowStart.x + 5.0f;

                    if (!entry.iconMachineId.empty()) {
                        if (const Machine* mach = gameData.findMachine(entry.iconMachineId)) {
                            ImTextureID tex = IconCache::instance().getMachineIcon(m_iconPackageId, *mach);
                            dl->AddImage(tex, ImVec2(x, midY - tabIconSize * 0.5f),
                                         ImVec2(x + tabIconSize, midY + tabIconSize * 0.5f));
                            x += tabIconSize + 5.0f;
                        }
                    }

                    const std::string cntStr = gamedata::formatWaivedCountWithCommas(entry.count);
                    const float cntW = ImGui::CalcTextSize(cntStr.c_str()).x;
                    const float cntX = rowStart.x + availW - cntW - 6.0f;
                    const float labelBudget = std::max(16.0f, cntX - x - 6.0f);
                    const std::string dispLabel = truncateTextToWidth(entry.label, labelBudget);

                    const ImU32 lblCol = (entry.count == 0 && entry.tabIndex >= 0) ? colTextMuted : colTextPrimary;
                    dl->AddText(ImVec2(x, midY - lineH * 0.5f), lblCol, dispLabel.c_str());
                    dl->AddText(ImVec2(cntX, midY - lineH * 0.5f), colTextMuted, cntStr.c_str());

                    if (hovered && (dispLabel != entry.label)) {
                        hoveredTooltip = entry.label + " (" + cntStr + ")";
                    }
                    ImGui::PopID();
                }
            }
            ImGui::PopItemFlag();
        }
        ImGui::EndChild();
        if (tabClicked) {
            filterChanged = syncSearchState() || filterChanged;
            m_recipePicker.highlightRow = 0;
            m_recipePicker.scrollToHighlight = true;
            matchCountInt = static_cast<int>(matchingIndices.size());
        }
        ImGui::SameLine();
    }

    // ------------------------------------------------------------------------
    // Zone 3: Main Clipped Recipe Table (Strict Per-Craft, 2-line Fixed Height)
    // ------------------------------------------------------------------------
    m_lastRecipePickerDrawnRows = 0;
    const float rowHeight = std::max(48.0f, lineH * 2.0f + 14.0f);
    const float chipIconSize = std::min(18.0f, fontSize + 2.0f);
    const float chipH = std::max(chipIconSize + 4.0f, lineH + 4.0f);

    if (matchingIndices.empty()) {
        if (ImGui::BeginChild("##RecipeEmptyState", ImVec2(0.0f, 0.0f),
                              ImGuiChildFlags_Borders, ImGuiWindowFlags_NoNavInputs)) {
            const char* emptyMsg = "No recipes match the current search and filters.";
            const ImVec2 avail = ImGui::GetContentRegionAvail();
            const ImVec2 txtSize = ImGui::CalcTextSize(emptyMsg);
            ImGui::SetCursorPos(ImVec2(std::max(8.0f, (avail.x - txtSize.x) * 0.5f),
                                       std::max(16.0f, avail.y * 0.4f)));
            ImGui::TextDisabled("%s", emptyMsg);
        }
        ImGui::EndChild();
    } else {
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(6.0f, 0.0f));
        const ImGuiTableFlags tableFlags =
            ImGuiTableFlags_SizingStretchProp |
            ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_RowBg |
            ImGuiTableFlags_BordersInnerV |
            ImGuiTableFlags_BordersOuter;
        if (ImGui::BeginTable("RecipeList", 3, tableFlags, ImVec2(0.0f, 0.0f))) {
            ImGui::GetCurrentWindow()->Flags |= ImGuiWindowFlags_NoNavInputs;
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Inputs (Per Craft)", ImGuiTableColumnFlags_WidthStretch, 0.31f);
            ImGui::TableSetupColumn("Recipe & Machine", ImGuiTableColumnFlags_WidthStretch, 0.38f);
            ImGui::TableSetupColumn("Outputs (Per Craft)", ImGuiTableColumnFlags_WidthStretch, 0.31f);
            ImGui::TableHeadersRow();

            const float tableViewH = std::max(rowHeight, ImGui::GetContentRegionAvail().y);
            m_recipePicker.lastVisibleRowCount = std::max(1, static_cast<int>(tableViewH / rowHeight));

            if (filterChanged) {
                ImGui::SetScrollY(0.0f);
            }
            if (m_recipePicker.scrollToHighlight) {
                const float scrollY = ImGui::GetScrollY();
                const float targetTop = static_cast<float>(m_recipePicker.highlightRow) * rowHeight;
                const float targetBottom = targetTop + rowHeight;
                if (targetTop < scrollY) {
                    ImGui::SetScrollY(targetTop);
                } else if (targetBottom > scrollY + tableViewH) {
                    ImGui::SetScrollY(std::max(0.0f, targetBottom - tableViewH));
                }
                m_recipePicker.scrollToHighlight = false;
            }

            const bool tableHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
            ImDrawList* dl = ImGui::GetWindowDrawList();

            struct PortChipLayout {
                ImTextureID icon = 0;
                bool hasIcon = false;
                std::string amountText;
                std::string chanceText;
                std::string tooltip;
                bool isSetup = false;
                float width = 0.0f;
            };

            auto measurePortChip = [&](const gamedata::RecipePort& p) {
                PortChipLayout chip;
                const std::string resId = p.res.value_or("");
                if (!resId.empty()) {
                    if (const Resource* res = gameData.findResource(resId)) {
                        chip.icon = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                        chip.hasIcon = true;
                    }
                }
                chip.amountText = gamedata::formatRecipePortAmount(gameData, p);
                if (!chip.hasIcon && p.resource_param.has_value() && !p.resource_param->empty()) {
                    chip.amountText = "? " + chip.amountText;
                }
                if (p.chance < 1.0 - 1e-6) {
                    chip.chanceText = numfmt::formatNumber(p.chance * 100.0, numfmt::DisplayPrecision::Auto) + "%";
                }
                chip.tooltip = buildRecipePortChipTooltip(gameData, p, chip.amountText);
                const float amtW = ImGui::CalcTextSize(chip.amountText.c_str()).x;
                const float chW = chip.chanceText.empty() ? 0.0f : (ImGui::CalcTextSize(chip.chanceText.c_str()).x + 3.0f);
                chip.width = 4.0f + (chip.hasIcon ? (chipIconSize + 3.0f) : 0.0f) + amtW + chW + 5.0f;
                return chip;
            };

            auto measureSetupChip = [&](const gamedata::SetupItem& s) {
                PortChipLayout chip;
                chip.isSetup = true;
                if (const Resource* res = gameData.findResource(s.resource)) {
                    chip.icon = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                    chip.hasIcon = true;
                }
                chip.amountText = "x" + numfmt::formatNumber(s.amount, numfmt::DisplayPrecision::Auto);
                chip.tooltip = buildSetupChipTooltip(gameData, s);
                const float amtW = ImGui::CalcTextSize(chip.amountText.c_str()).x;
                chip.width = 4.0f + (chip.hasIcon ? (chipIconSize + 3.0f) : 0.0f) + amtW + 5.0f;
                return chip;
            };

            auto drawChip = [&](const PortChipLayout& chip, float x, float midY) {
                const ImVec2 cMin(x, midY - chipH * 0.5f);
                const ImVec2 cMax(x + chip.width, midY + chipH * 0.5f);
                dl->AddRectFilled(cMin, cMax, chip.isSetup ? colSetupBg : colChipBg, 3.0f);
                dl->AddRect(cMin, cMax, chip.isSetup ? colSetupBorder : colChipBorder, 3.0f);
                float cx = x + 4.0f;
                if (chip.hasIcon) {
                    dl->AddImage(chip.icon,
                                 ImVec2(cx, midY - chipIconSize * 0.5f),
                                 ImVec2(cx + chipIconSize, midY + chipIconSize * 0.5f));
                    cx += chipIconSize + 3.0f;
                }
                dl->AddText(ImVec2(cx, midY - lineH * 0.5f), colTextPrimary, chip.amountText.c_str());
                if (!chip.chanceText.empty()) {
                    cx += ImGui::CalcTextSize(chip.amountText.c_str()).x + 3.0f;
                    dl->AddText(ImVec2(cx, midY - lineH * 0.5f), colChanceText, chip.chanceText.c_str());
                }
                if (tableHovered && ImGui::IsMouseHoveringRect(cMin, cMax)) {
                    hoveredTooltip = chip.tooltip;
                }
            };

            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            ImGuiListClipper clipper;
            clipper.Begin(matchCountInt, rowHeight);
            while (clipper.Step()) {
                for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                    const uint32_t recipeIdx = matchingIndices[static_cast<size_t>(row)];
                    if (recipeIdx >= gameData.recipes.size()) continue;
                    const Recipe& recipe = gameData.recipes[recipeIdx];
                    ++m_lastRecipePickerDrawnRows;

                    const bool isHighlighted = (row == m_recipePicker.highlightRow);
                    ImGui::PushID(static_cast<int>(recipeIdx));
                    ImGui::TableNextRow(ImGuiTableRowFlags_None, rowHeight);

                    // Resolve visible compatible machines once per visible row (shared by extra_ports & Column 1).
                    std::string activeMachId = resolveSelectedPickerMachineId(recipe);
                    if (activeMachId.empty() && hasActiveContext && !m_recipePicker.contextDismissed &&
                        !portResourceKey.empty()) {
                        const gamedata::RecipeSearchContextKind ctxKind = portIsInput
                            ? gamedata::RecipeSearchContextKind::ProducingResource
                            : gamedata::RecipeSearchContextKind::ConsumingResource;
                        activeMachId = m_recipeSearchState.findCompatibleMachineForContext(
                            gameData, recipeSearchIndex(), recipeIdx, ctxKind, portResourceKey,
                            &resolvedGlobals, globalsRevision, &visibility);
                    }
                    std::vector<const Machine*> compatMachines;
                    compatMachines.reserve(recipe.compatible_machine_ids.size());
                    for (uint32_t mIdx : recipeSearchIndex().recipeMachines(recipeIdx)) {
                        if (mIdx < gameData.machines.size() && visibility.isMachineVisible(mIdx)) {
                            compatMachines.push_back(&gameData.machines[mIdx]);
                        }
                    }
                    if (!activeMachId.empty()) {
                        for (size_t mi = 1; mi < compatMachines.size(); ++mi) {
                            if (compatMachines[mi]->id == activeMachId) {
                                std::swap(compatMachines[0], compatMachines[mi]);
                                break;
                            }
                        }
                    }
                    const std::string primaryMachId = !compatMachines.empty() ? compatMachines[0]->id : std::string{};
                    const auto& visibleExtraPorts = m_recipeSearchState.evaluateVisibleExtraPorts(
                        gameData, recipeSearchIndex(), recipeIdx, primaryMachId,
                        &resolvedGlobals, globalsRevision);

                    // ---- Column 0: Full-row Selectable + Per-Craft Inputs & Setup ----
                    ImGui::TableNextColumn();
                    const ImVec2 col0Screen = ImGui::GetCursorScreenPos();
                    const float col0W = ImGui::GetContentRegionAvail().x;
                    if (ImGui::Selectable("##recipe_row", isHighlighted,
                                          ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap,
                                          ImVec2(0.0f, rowHeight))) {
                        confirmedRecipeIdx = recipeIdx;
                    }
                    if (isHighlighted) {
                        dl->AddRectFilled(
                            ImVec2(col0Screen.x - 6.0f, col0Screen.y + 2.0f),
                            ImVec2(col0Screen.x - 3.0f, col0Screen.y + rowHeight - 2.0f),
                            colRowAccent);
                    }

                    const float midY = col0Screen.y + rowHeight * 0.5f;
                    {
                        std::vector<PortChipLayout> inChips;
                        inChips.reserve(recipe.in.size() + visibleExtraPorts.size());
                        for (const auto& p : recipe.in) {
                            inChips.push_back(measurePortChip(p));
                        }
                        for (const auto& ep : visibleExtraPorts) {
                            if (ep.dir == "out") continue;
                            gamedata::RecipePort synth;
                            synth.res = ep.resource;
                            synth.amount = ep.amount_per_craft;
                            synth.chance = 1.0;
                            inChips.push_back(measurePortChip(synth));
                        }
                        std::vector<PortChipLayout> setupChips;
                        setupChips.reserve(recipe.setup.size());
                        for (const auto& s : recipe.setup) {
                            setupChips.push_back(measureSetupChip(s));
                        }

                        const float gap = 4.0f;
                        const float maxRight = col0Screen.x + col0W;
                        const float overflowReserve = 28.0f;
                        float cx = col0Screen.x;
                        size_t drawnIn = 0;
                        std::string overflowTip;

                        for (size_t i = 0; i < inChips.size(); ++i) {
                            const bool hasMore = (i + 1 < inChips.size()) || !setupChips.empty();
                            const float limit = hasMore ? (maxRight - overflowReserve) : maxRight;
                            if (cx > col0Screen.x && cx + inChips[i].width > limit) {
                                for (size_t k = i; k < inChips.size(); ++k) {
                                    if (!overflowTip.empty()) overflowTip += "\n";
                                    overflowTip += inChips[k].tooltip;
                                }
                                break;
                            }
                            drawChip(inChips[i], cx, midY);
                            cx += inChips[i].width + gap;
                            ++drawnIn;
                        }

                        size_t drawnSetup = 0;
                        if (!setupChips.empty() && drawnIn == inChips.size()) {
                            if (drawnIn > 0 && cx + 6.0f < maxRight - overflowReserve) {
                                dl->AddLine(ImVec2(cx + 1.0f, midY - chipH * 0.42f),
                                            ImVec2(cx + 1.0f, midY + chipH * 0.42f), colDivider, 1.0f);
                                cx += 6.0f;
                            }
                            for (size_t i = 0; i < setupChips.size(); ++i) {
                                const bool hasMore = (i + 1 < setupChips.size());
                                const float limit = hasMore ? (maxRight - overflowReserve) : maxRight;
                                if (cx > col0Screen.x && cx + setupChips[i].width > limit) {
                                    for (size_t k = i; k < setupChips.size(); ++k) {
                                        if (!overflowTip.empty()) overflowTip += "\n";
                                        overflowTip += setupChips[k].tooltip;
                                    }
                                    break;
                                }
                                drawChip(setupChips[i], cx, midY);
                                cx += setupChips[i].width + gap;
                                ++drawnSetup;
                            }
                        } else if (!setupChips.empty()) {
                            for (const auto& sc : setupChips) {
                                if (!overflowTip.empty()) overflowTip += "\n";
                                overflowTip += sc.tooltip;
                            }
                        }

                        const size_t hiddenCount = (inChips.size() - drawnIn) + (setupChips.size() - drawnSetup);
                        if (hiddenCount > 0) {
                            const std::string plusTxt = "+" + std::to_string(hiddenCount);
                            const float pw = ImGui::CalcTextSize(plusTxt.c_str()).x + 8.0f;
                            const ImVec2 pMin(cx, midY - chipH * 0.5f);
                            const ImVec2 pMax(std::min(maxRight, cx + pw), midY + chipH * 0.5f);
                            dl->AddRectFilled(pMin, pMax, colChipBg, 3.0f);
                            dl->AddRect(pMin, pMax, colChipBorder, 3.0f);
                            dl->AddText(ImVec2(pMin.x + 4.0f, midY - lineH * 0.5f), colTextMuted, plusTxt.c_str());
                            if (tableHovered && ImGui::IsMouseHoveringRect(pMin, pMax)) {
                                hoveredTooltip = overflowTip;
                            }
                        }
                    }

                    // ---- Column 1: Recipe Name + Visible-Row row_meta (Line 1), Machine(s) + Craft Time (Line 2) ----
                    ImGui::TableNextColumn();
                    const ImVec2 col1Screen = ImGui::GetCursorScreenPos();
                    const float col1W = ImGui::GetContentRegionAvail().x;
                    const float line1Y = col1Screen.y + std::max(3.0f, (rowHeight - (lineH * 2.0f + 4.0f)) * 0.5f);
                    const float line2Y = line1Y + lineH + 4.0f;

                    // Evaluate row_meta strictly for this visible row only!
                    const auto& rowMeta = m_recipeSearchState.evaluateVisibleRowMeta(
                        gameData, recipeIdx, &resolvedGlobals, globalsRevision);

                    // Layout Line 1 badges right-aligned so recipe name gets the remaining left space
                    const float badgesRightX = col1Screen.x + col1W;
                    struct MetaPillDraw {
                        std::string text;
                        std::string tip;
                        float w = 0.0f;
                    };
                    std::vector<MetaPillDraw> pills;
                    pills.reserve(rowMeta.size());
                    for (const auto& m : rowMeta) {
                        if (!m.visible || m.text.empty()) continue;
                        MetaPillDraw mp;
                        mp.text = m.text;
                        mp.tip = m.label.empty() ? m.text : (m.label + ": " + m.text);
                        mp.w = ImGui::CalcTextSize(mp.text.c_str()).x + 10.0f;
                        pills.push_back(std::move(mp));
                    }

                    const float maxPillsBudget = col1W * 0.52f;
                    float drawPillsX = badgesRightX;
                    for (auto it = pills.rbegin(); it != pills.rend(); ++it) {
                        if ((badgesRightX - (drawPillsX - it->w)) > maxPillsBudget && drawPillsX < badgesRightX) {
                            break;
                        }
                        drawPillsX -= it->w;
                        const ImVec2 bMin(drawPillsX, line1Y - 1.0f);
                        const ImVec2 bMax(drawPillsX + it->w, line1Y + lineH + 1.0f);
                        dl->AddRectFilled(bMin, bMax, colMetaBg, 3.0f);
                        dl->AddRect(bMin, bMax, colMetaBorder, 3.0f);
                        dl->AddText(ImVec2(drawPillsX + 5.0f, line1Y), colMetaText, it->text.c_str());
                        if (tableHovered && !it->tip.empty() && ImGui::IsMouseHoveringRect(bMin, bMax)) {
                            hoveredTooltip = it->tip;
                        }
                        drawPillsX -= 4.0f;
                    }

                    const float nameBudget = std::max(24.0f, drawPillsX - col1Screen.x - 4.0f);
                    const std::string dispName = truncateTextToWidth(recipe.name, nameBudget);
                    dl->AddText(ImVec2(col1Screen.x, line1Y), colTextPrimary, dispName.c_str());
                    if (tableHovered && dispName != recipe.name &&
                        ImGui::IsMouseHoveringRect(ImVec2(col1Screen.x, line1Y),
                                                   ImVec2(col1Screen.x + nameBudget, line1Y + lineH))) {
                        hoveredTooltip = recipe.name;
                    }

                    // Line 2: Compatible machine icons (selected machine first!) + primary machine name + "+N" + Per-Craft time
                    {
                        const std::string timeStr = gamedata::formatRecipeCraftTime(gameData, recipe);
                        const float timeW = ImGui::CalcTextSize(timeStr.c_str()).x;
                        const float timeX = col1Screen.x + col1W - timeW;
                        dl->AddText(ImVec2(timeX, line2Y), colTextMuted, timeStr.c_str());

                        float mx = col1Screen.x;
                        const float machMaxX = timeX - 8.0f;
                        const float machIconSize = std::min(15.0f, lineH);
                        const float machMidY = line2Y + lineH * 0.5f;
                        const size_t shownIcons = std::min<size_t>(compatMachines.size(), 3);
                        for (size_t mi = 0; mi < shownIcons; ++mi) {
                            if (mx + machIconSize > machMaxX) break;
                            ImTextureID mTex = IconCache::instance().getMachineIcon(m_iconPackageId, *compatMachines[mi]);
                            dl->AddImage(mTex,
                                         ImVec2(mx, machMidY - machIconSize * 0.5f),
                                         ImVec2(mx + machIconSize, machMidY + machIconSize * 0.5f));
                            mx += machIconSize + 3.0f;
                        }

                        std::string extraMachPill;
                        float extraPillW = 0.0f;
                        if (compatMachines.size() > 3) {
                            extraMachPill = "+" + std::to_string(compatMachines.size() - 3);
                            extraPillW = ImGui::CalcTextSize(extraMachPill.c_str()).x + 10.0f;
                        }

                        if (!compatMachines.empty()) {
                            const float nameRoom = std::max(0.0f, machMaxX - mx - (extraPillW > 0.0f ? (extraPillW + 4.0f) : 0.0f));
                            if (nameRoom > 16.0f) {
                                const std::string mLabel = truncateTextToWidth(compatMachines[0]->name, nameRoom);
                                dl->AddText(ImVec2(mx, line2Y), colTextMuted, mLabel.c_str());
                                mx += ImGui::CalcTextSize(mLabel.c_str()).x + 4.0f;
                            }
                            if (extraPillW > 0.0f && mx + extraPillW <= machMaxX + 2.0f) {
                                const ImVec2 eMin(mx, line2Y);
                                const ImVec2 eMax(mx + extraPillW, line2Y + lineH);
                                dl->AddRectFilled(eMin, eMax, colChipBg, 3.0f);
                                dl->AddRect(eMin, eMax, colChipBorder, 3.0f);
                                dl->AddText(ImVec2(mx + 4.0f, line2Y), colTextMuted, extraMachPill.c_str());
                            }
                            if (tableHovered && compatMachines.size() > 1 &&
                                ImGui::IsMouseHoveringRect(ImVec2(col1Screen.x, line2Y),
                                                           ImVec2(machMaxX, line2Y + lineH))) {
                                std::string tip = "Compatible machines:";
                                const size_t maxList = std::min<size_t>(compatMachines.size(), 12);
                                for (size_t mi = 0; mi < maxList; ++mi) {
                                    tip += "\n  - " + compatMachines[mi]->name;
                                }
                                if (compatMachines.size() > maxList) {
                                    tip += "\n  ...and " + std::to_string(compatMachines.size() - maxList) + " more";
                                }
                                hoveredTooltip = std::move(tip);
                            }
                        } else if (recipe.category.has_value() && !recipe.category->empty()) {
                            const std::string catLabel = truncateTextToWidth(*recipe.category, std::max(0.0f, machMaxX - mx));
                            dl->AddText(ImVec2(mx, line2Y), colTextMuted, catLabel.c_str());
                        }
                    }

                    // ---- Column 2: Per-Craft Outputs (Right-Aligned) ----
                    ImGui::TableNextColumn();
                    const ImVec2 col2Screen = ImGui::GetCursorScreenPos();
                    const float col2W = ImGui::GetContentRegionAvail().x;
                    {
                        std::vector<PortChipLayout> outChips;
                        outChips.reserve(recipe.out.size() + visibleExtraPorts.size());
                        for (const auto& p : recipe.out) {
                            outChips.push_back(measurePortChip(p));
                        }
                        for (const auto& ep : visibleExtraPorts) {
                            if (ep.dir != "out") continue;
                            gamedata::RecipePort synth;
                            synth.res = ep.resource;
                            synth.amount = ep.amount_per_craft;
                            synth.chance = 1.0;
                            outChips.push_back(measurePortChip(synth));
                        }

                        const float gap = 4.0f;
                        const float overflowReserve = 28.0f;
                        std::vector<size_t> fitIndices;
                        fitIndices.reserve(outChips.size());
                        float usedW = 0.0f;
                        std::string overflowTip;

                        for (size_t i = 0; i < outChips.size(); ++i) {
                            const float nextW = usedW + (fitIndices.empty() ? 0.0f : gap) + outChips[i].width;
                            const bool hasMore = (i + 1 < outChips.size());
                            const float limit = hasMore ? (col2W - overflowReserve) : col2W;
                            if (!fitIndices.empty() && nextW > limit) {
                                for (size_t k = i; k < outChips.size(); ++k) {
                                    if (!overflowTip.empty()) overflowTip += "\n";
                                    overflowTip += outChips[k].tooltip;
                                }
                                break;
                            }
                            fitIndices.push_back(i);
                            usedW = nextW;
                        }

                        const size_t hiddenCount = outChips.size() - fitIndices.size();
                        std::string plusTxt;
                        float plusW = 0.0f;
                        if (hiddenCount > 0) {
                            plusTxt = "+" + std::to_string(hiddenCount);
                            plusW = ImGui::CalcTextSize(plusTxt.c_str()).x + 8.0f;
                            usedW += (fitIndices.empty() ? 0.0f : gap) + plusW;
                        }

                        float ox = col2Screen.x + std::max(0.0f, col2W - usedW);
                        for (size_t idx : fitIndices) {
                            drawChip(outChips[idx], ox, midY);
                            ox += outChips[idx].width + gap;
                        }
                        if (hiddenCount > 0) {
                            const ImVec2 pMin(ox, midY - chipH * 0.5f);
                            const ImVec2 pMax(std::min(col2Screen.x + col2W, ox + plusW), midY + chipH * 0.5f);
                            dl->AddRectFilled(pMin, pMax, colChipBg, 3.0f);
                            dl->AddRect(pMin, pMax, colChipBorder, 3.0f);
                            dl->AddText(ImVec2(pMin.x + 4.0f, midY - lineH * 0.5f), colTextMuted, plusTxt.c_str());
                            if (tableHovered && ImGui::IsMouseHoveringRect(pMin, pMax)) {
                                hoveredTooltip = overflowTip;
                            }
                        }
                    }

                    ImGui::PopID();
                }
            }
            ImGui::PopItemFlag();
            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
    }

    if (!hoveredTooltip.empty()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(360.0f);
        ImGui::TextUnformatted(hoveredTooltip.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }

    if (confirmedRecipeIdx.has_value() && *confirmedRecipeIdx < gameData.recipes.size()) {
        confirmRecipeSelection(
            gameData.recipes[*confirmedRecipeIdx],
            hasActiveContext,
            portResourceKey,
            portIsInput);
    }

    ImGui::EndPopup();
}

