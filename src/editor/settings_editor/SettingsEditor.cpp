#include "SettingsEditor.h"
#include "services/FontRegistry.h"
#include "services/GameDataCache.h"
#include "services/IconCache.h"
#include "services/SettingsManager.h"
#include "imgui.h"
#include "nfd.h"

#include <cstring>
#include <thread>
#include <utility>

void SettingsEditor::draw() {
    if (!m_isOpen) return;

    int flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(800, 600));
    ImGui::Begin("Settings", &m_isOpen, flags);
    ImGui::PopStyleVar();

    drawLeftPanel();
    ImGui::SameLine();
    drawRightPanel();

    drawBottomPanel();
    ImGui::End();
}

void SettingsEditor::drawLeftPanel() {
    ImGui::BeginChild("LeftPanel", ImVec2(220, -40), true, ImGuiWindowFlags_NoScrollbar);
    ImGui::TextUnformatted("Settings");
    ImGui::Separator();

    for (const auto &cat : m_categories) {
        bool isSelected = (m_selCategory == cat);
        if (ImGui::Selectable(cat.c_str(), isSelected, 0, ImVec2(0, 0))) {
            m_selCategory = cat;
        }
    }

    ImGui::EndChild();
}


void SettingsEditor::drawRightPanel() {
    if (m_folderDialog && m_folderDialog->isReady.load()) {
        std::string res;
        std::string target;
        {
            std::lock_guard<std::mutex> lock(m_folderDialog->mutex);
            res = m_folderDialog->resultPath;
            target = m_folderDialog->target;
            m_folderDialog->resultPath.clear();
            m_folderDialog->target.clear();
            m_folderDialog->isReady = false;
        }
        if (!res.empty()) {
            if (target == "DEFAULT_PROJECT") {
                std::strncpy(m_bufDefaultProjectPath.data(), res.c_str(), m_bufDefaultProjectPath.size() - 1);
                m_bufDefaultProjectPath[m_bufDefaultProjectPath.size() - 1] = '\0';
                m_editSettings.defaultProjectPath = res;
                m_isDirty = true;
            } else if (target == "GAME_DATA") {
                std::strncpy(m_bufGameDataPath.data(), res.c_str(), m_bufGameDataPath.size() - 1);
                m_bufGameDataPath[m_bufGameDataPath.size() - 1] = '\0';
                m_editSettings.gameDataPath = res;
                rescanGameDataForFallback();
                m_isDirty = true;
            }
        }
    }

    ImGui::BeginChild("RightPanel", ImVec2(0, -40), false);

    if (m_selCategory == "General") {
        ImGui::TextWrapped("General application settings.");
        ImGui::Spacing();

        float totalWidth = ImGui::GetContentRegionAvail().x;
        float buttonWidth = 60.0f;
        float spacing = ImGui::GetStyle().ItemSpacing.x;
        float inputWidth = totalWidth - buttonWidth - spacing;


        // Default Project Path
        ImGui::TextUnformatted("Default Project Path");
        ImGui::PushID("DefaultProjectPath");
        ImGui::PushItemWidth(inputWidth);
        ImGui::InputText("", m_bufDefaultProjectPath.data(), (int)m_bufDefaultProjectPath.size());
        ImGui::PopItemWidth();
        ImGui::SameLine();
        if (ImGui::Button("Browse...", ImVec2(buttonWidth, 0))) {
            if (!m_folderDialog->isRunning.load()) {
                m_folderDialog->isRunning = true;
                std::string defaultPath = m_bufDefaultProjectPath.data();
                auto dialog = m_folderDialog;
                std::string target = "DEFAULT_PROJECT";
                std::thread([dialog, defaultPath, target]() {
                    nfdu8char_t *outPath = nullptr;
                    nfdpickfolderu8args_t args = {0};
                    args.defaultPath = defaultPath.empty() ? nullptr : defaultPath.c_str();
                    nfdresult_t result = NFD_PickFolderU8_With(&outPath, &args);
                    if (result == NFD_OKAY && outPath) {
                        std::lock_guard<std::mutex> lock(dialog->mutex);
                        dialog->target = target;
                        dialog->resultPath = outPath;
                        dialog->isReady = true;
                        NFD_FreePathU8(outPath);
                    }
                    dialog->isRunning = false;
                }).detach();
            }
        }
        // update settings from buffer if user typed
        std::string newDefaultPath = std::string(m_bufDefaultProjectPath.data());
        if (newDefaultPath != m_editSettings.defaultProjectPath.string()) {
            m_editSettings.defaultProjectPath = newDefaultPath;
            m_isDirty = true;
        }
        ImGui::PopID();

        ImGui::Spacing();

        // Game Data Path
        ImGui::TextUnformatted("Game Data Path");
        ImGui::PushID("GameDataPath");
        ImGui::PushItemWidth(inputWidth);
        ImGui::InputText("", m_bufGameDataPath.data(), (int)m_bufGameDataPath.size());
        ImGui::PopItemWidth();
        ImGui::SameLine();
        if (ImGui::Button("Browse...", ImVec2(buttonWidth, 0))) {
            if (!m_folderDialog->isRunning.load()) {
                m_folderDialog->isRunning = true;
                std::string defaultPath = m_bufGameDataPath.data();
                auto dialog = m_folderDialog;
                std::string target = "GAME_DATA";
                std::thread([dialog, defaultPath, target]() {
                    nfdu8char_t *outPath = nullptr;
                    nfdpickfolderu8args_t args = {0};
                    args.defaultPath = defaultPath.empty() ? nullptr : defaultPath.c_str();
                    nfdresult_t result = NFD_PickFolderU8_With(&outPath, &args);
                    if (result == NFD_OKAY && outPath) {
                        std::lock_guard<std::mutex> lock(dialog->mutex);
                        dialog->target = target;
                        dialog->resultPath = outPath;
                        dialog->isReady = true;
                        NFD_FreePathU8(outPath);
                    }
                    dialog->isRunning = false;
                }).detach();
            }
        }
        std::string newGameDataPath = std::string(m_bufGameDataPath.data());
        if (newGameDataPath != m_editSettings.gameDataPath.string()) {
            m_editSettings.gameDataPath = newGameDataPath;
            rescanGameDataForFallback();
            m_isDirty = true;
        }

        ImGui::Spacing();

        if (ImGui::Checkbox("Open previous projects on startup", &m_editSettings.restorePreviousSession)) {
            m_isDirty = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("If enabled, the application will reopen the projects that were open when it was last closed.");

        ImGui::Spacing();

        if (ImGui::InputInt("Max Recent Files", &m_editSettings.maxRecentFiles)) {
            m_editSettings.maxRecentFiles = std::max(1, std::min(50, m_editSettings.maxRecentFiles));
            m_isDirty = true;
        }
        ImGui::SameLine();
        ImGui::TextDisabled("(1 - 50)");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Maximum number of recent files to track in the File menu.");

        ImGui::PopID();
    }
    else if (m_selCategory == "Editor") {
        ImGui::TextWrapped("Editor behaviour settings.");
        ImGui::Spacing();

        // Auto-save toggle
        if (ImGui::Checkbox("Enable Auto-Save", &m_editSettings.autoSaveEnabled)) {
            m_isDirty = true;
        }
        ImGui::SameLine();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Automatically save projects in background.");

        // Auto-save interval (only when enabled)
        if (m_editSettings.autoSaveEnabled) {
            ImGui::PushItemWidth(120);
            if (ImGui::InputInt("Auto-Save Interval (minutes)", &m_editSettings.autoSaveIntervalMinutes)) {
                // clamp reasonable values
                m_editSettings.autoSaveIntervalMinutes = std::max(1, std::min(60, m_editSettings.autoSaveIntervalMinutes));
                m_isDirty = true;
            }
            ImGui::PopItemWidth();
            ImGui::SameLine();
            ImGui::TextDisabled("(1 - 60)");
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("How often the editor auto-saves when enabled.");
        }

        ImGui::Spacing();

        // maxUndoHistory
        ImGui::PushItemWidth(160);
        if (ImGui::InputInt("Max Undo History", &m_editSettings.maxUndoHistory)) {
            m_editSettings.maxUndoHistory = std::max(1, std::min(10000, m_editSettings.maxUndoHistory));
            m_isDirty = true;
        }
        ImGui::PopItemWidth();
        ImGui::SameLine();
        ImGui::TextDisabled("(1 - 10000)");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Number of undo steps stored in memory.");

        ImGui::Spacing();

        const char* navigateButtons[] = { "Right", "Middle" };
        int current = m_editSettings.navigationButtonIndex - 1;

        if (ImGui::Combo("Navigate mouse button", &current, navigateButtons, IM_ARRAYSIZE(navigateButtons))) {
            m_editSettings.navigationButtonIndex = current + 1;
            m_isDirty = true;
        }

        ImGui::Spacing();
        ImGui::SeparatorText("Grid Snapping");

        if (ImGui::Checkbox("Snap to Grid", &m_editSettings.snapToGrid)) {
            m_isDirty = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Snap dragged nodes and link waypoints to the grid (off by default).");
        }

        ImGui::PushItemWidth(120);
        if (ImGui::InputFloat("Grid Snap Size (px)", &m_editSettings.gridSnapSize, 4.0f, 16.0f, "%.0f")) {
            m_editSettings.gridSnapSize = grid_snap::clampGridSnapSize(m_editSettings.gridSnapSize);
            m_isDirty = true;
        }
        ImGui::PopItemWidth();
        ImGui::SameLine();
        ImGui::TextDisabled("(4 - 128 px)");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Grid spacing in canvas units used when snapping nodes and waypoints.");
        }

        const char* snapModes[] = { "Tap to Toggle", "Hold to Invert" };
        int snapModeIdx = (m_editSettings.snapModifierMode == SnapModifierMode::HoldInvert) ? 1 : 0;
        ImGui::PushItemWidth(180);
        if (ImGui::Combo("Alt Snap Modifier", &snapModeIdx, snapModes, IM_ARRAYSIZE(snapModes))) {
            m_editSettings.snapModifierMode = (snapModeIdx == 1)
                ? SnapModifierMode::HoldInvert
                : SnapModifierMode::TapToggle;
            m_isDirty = true;
        }
        ImGui::PopItemWidth();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Tap to Toggle (default): Tap Alt cleanly on the canvas to toggle Snap to Grid on/off\n"
                "(Alt+Click link delete and Alt+Drag marquee never toggle snap).\n"
                "Hold to Invert: Hold Alt while dragging to temporarily invert Snap to Grid.");
        }

        ImGui::Spacing();
        ImGui::SeparatorText("Auto-Layout");

        const char* layoutSpacings[] = { "Compact", "Standard", "Spacious" };
        int layoutSpacingIdx = static_cast<int>(m_editSettings.autoLayoutSpacing);
        if (layoutSpacingIdx < 0 || layoutSpacingIdx >= IM_ARRAYSIZE(layoutSpacings)) {
            layoutSpacingIdx = 1;
        }
        ImGui::PushItemWidth(180);
        if (ImGui::Combo("Spacing Preset", &layoutSpacingIdx, layoutSpacings, IM_ARRAYSIZE(layoutSpacings))) {
            m_editSettings.autoLayoutSpacing = static_cast<AutoLayoutSpacing>(layoutSpacingIdx);
            m_isDirty = true;
        }
        ImGui::PopItemWidth();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Controls horizontal layer gap and vertical node spacing used by Auto-Arrange (Ctrl+L).");
        }

        ImGui::Spacing();

        if (ImGui::Checkbox("Show Debug Info", &m_editSettings.showDebugInfo)) {
            m_isDirty = true;
        }
        ImGui::SameLine();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Toggle display of debug information in the node editor.");
    }
    else if (m_selCategory == "Appearance") {
        ImGui::TextWrapped("Theme / appearance settings.");
        ImGui::Spacing();

        // themeName combo
        const char* themes[] = { "Dark", "Light" };
        int current = 0;
        for (int i = 0; i < IM_ARRAYSIZE(themes); ++i) {
            if (m_editSettings.themeName == themes[i]) { current = i; break; }
        }
        if (ImGui::Combo("Theme", &current, themes, IM_ARRAYSIZE(themes))) {
            m_editSettings.themeName = themes[current];
            m_isDirty = true;
        }
        ImGui::SameLine();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Select the editor theme.");
        ImGui::Spacing();

        if (ImGui::Checkbox("Show Grid in Node Editor", &m_editSettings.showGrid)) {
            m_isDirty = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Toggle background grid visibility in the node editor.");

        const char* densities[] = { "Minimal", "Default", "Detailed" };
        int densityIdx = static_cast<int>(m_editSettings.nodeDensity);
        if (densityIdx < 0 || densityIdx >= IM_ARRAYSIZE(densities)) densityIdx = 1;
        if (ImGui::Combo("Node Density", &densityIdx, densities, IM_ARRAYSIZE(densities))) {
            m_editSettings.nodeDensity = static_cast<NodeDensity>(densityIdx);
            m_isDirty = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Controls how much detail is displayed on node cards.");

        const char* linkStyles[] = { "Bezier", "Straight", "Right-Angle" };
        int linkStyleIdx = static_cast<int>(m_editSettings.linkStyle);
        if (linkStyleIdx < 0 || linkStyleIdx >= IM_ARRAYSIZE(linkStyles)) linkStyleIdx = 0;
        if (ImGui::Combo("Link Style", &linkStyleIdx, linkStyles, IM_ARRAYSIZE(linkStyles))) {
            m_editSettings.linkStyle = static_cast<LinkStyle>(linkStyleIdx);
            m_isDirty = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Routing style for wires between pins (Bezier, Straight, or Orthogonal Right-Angle).");

        ImGui::Spacing();
        ImGuiIO& io = ImGui::GetIO();

        if (ImGui::BeginCombo("Fonts###Selector", m_editSettings.fontName.c_str()))
        {
            const auto& registeredUiFonts = FontRegistry::instance().uiFonts();
            auto drawFontOption = [&](ImFont* font) {
                if (!font) return;
                ImGui::PushID(font);
                if (ImGui::Selectable(font->GetDebugName(), font->GetDebugName() == m_editSettings.fontName)) {
                    m_editSettings.fontName = font->GetDebugName();
                    m_isDirty = true;
                }
                if (font->GetDebugName() == m_editSettings.fontName)
                    ImGui::SetItemDefaultFocus();
                ImGui::PopID();
            };
            if (!registeredUiFonts.empty()) {
                for (ImFont* font : registeredUiFonts) {
                    drawFontOption(font);
                }
            } else {
                for (ImFont* font : io.Fonts->Fonts) {
                    drawFontOption(font);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Select the application font.");
        ImGui::Spacing();
        if (ImGui::SliderFloat("FontSizeBase", &m_editSettings.fontSize,  8.0f, 32.0f, "%.0f")) {
            m_editSettings.fontSize = std::max(8.0f, std::min(32.0f, m_editSettings.fontSize));
            m_isDirty = true;
        }
        ImGui::SameLine();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Base font size for scaling UI elements.");

        ImGui::Spacing();
        ImGui::SeparatorText("Icons");

        if (ImGui::Checkbox("Use icons from other game packs when missing", &m_editSettings.iconFallback.enabled)) {
            m_isDirty = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "When an icon is missing in the active pack, search other installed packs\n"
                "(same game first, then the priority order below) by exact ID, then display name.");
        }

        ImGui::Spacing();
        ImGui::TextUnformatted("Fallback game priority:");
        ImGui::SameLine();
        if (ImGui::SmallButton("Rescan")) {
            rescanGameDataForFallback();
            IconCache::instance().refreshScannedPackages(m_scannedPackages);
            GameDataCache::instance().invalidateAll();
            if (m_displayFallbackOrder != m_savedSettings.iconFallback.order) {
                m_editSettings.iconFallback.order = m_displayFallbackOrder;
                m_isDirty = true;
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Rescan Game Data Path for installed game packs.");
        }

        ImGui::BeginDisabled(!m_editSettings.iconFallback.enabled);
        ImGui::BeginChild("##icon_fallback_order", ImVec2(0, 150), true);
        if (m_displayFallbackOrder.empty()) {
            ImGui::TextDisabled("No game packs found in Game Data Path.");
        } else {
            for (size_t i = 0; i < m_displayFallbackOrder.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));

                ImGui::BeginDisabled(i == 0);
                if (ImGui::SmallButton("Up")) {
                    moveFallbackGame(i, -1);
                }
                ImGui::EndDisabled();

                ImGui::SameLine();
                ImGui::BeginDisabled(i + 1 >= m_displayFallbackOrder.size());
                if (ImGui::SmallButton("Down")) {
                    moveFallbackGame(i, 1);
                }
                ImGui::EndDisabled();

                ImGui::SameLine();
                const std::string& gid = m_displayFallbackOrder[i];
                auto nameIt = m_scannedGameNames.find(gid);
                if (nameIt != m_scannedGameNames.end() && !nameIt->second.empty() && nameIt->second != gid) {
                    ImGui::Text("%s", gid.c_str());
                    ImGui::SameLine();
                    ImGui::TextDisabled("(%s)", nameIt->second.c_str());
                } else {
                    ImGui::Text("%s", gid.c_str());
                }

                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        ImGui::EndDisabled();
    }

    ImGui::EndChild();
}

void SettingsEditor::drawBottomPanel() {
    ImGui::BeginChild("BottomPanel", ImVec2(0, 40), false);

    float panelWidth = ImGui::GetWindowWidth();
    float buttonWidth = 90.0f;
    float spacing = ImGui::GetStyle().ItemSpacing.x;
    float totalWidth = buttonWidth * 2 + spacing;

    ImGui::SetCursorPosX(panelWidth - totalWidth - 10.0f); // small right margin

    // Apply button (only active when dirty)
    bool disabled = !m_isDirty;
    if (disabled) ImGui::BeginDisabled();
    if (ImGui::Button("Apply", ImVec2(buttonWidth, 0))) {
        applyChanges();
    }
    if (disabled) ImGui::EndDisabled();

    ImGui::SameLine();

    if (ImGui::Button("Cancel", ImVec2(buttonWidth, 0))) {
        // revert edited values and close editor
        revertChanges();
        m_isOpen = false;
    }

    ImGui::EndChild();
}


bool SettingsEditor::moveFallbackGame(size_t index, int delta) {
    if (index >= m_displayFallbackOrder.size() || delta == 0) {
        return false;
    }
    if (delta < 0 && index == 0) {
        return false;
    }
    if (delta > 0 && index + 1 >= m_displayFallbackOrder.size()) {
        return false;
    }
    const size_t targetIdx = (delta < 0) ? (index - 1) : (index + 1);
    std::swap(m_displayFallbackOrder[index], m_displayFallbackOrder[targetIdx]);
    m_editSettings.iconFallback.order = m_displayFallbackOrder;
    m_isDirty = true;
    return true;
}

void SettingsEditor::rescanGameDataForFallback() {
    m_lastScannedGameDataPath = m_editSettings.gameDataPath;
    m_scannedPackages = scanForGameData(m_editSettings.gameDataPath);
    m_scannedGameNames.clear();
    for (const auto& pkg : m_scannedPackages) {
        if (!pkg.uuid.empty() && !m_scannedGameNames.contains(pkg.uuid)) {
            m_scannedGameNames.emplace(pkg.uuid, pkg.gameName);
        }
    }
    m_displayFallbackOrder = mergeIconFallbackOrder(m_editSettings.iconFallback.order, m_scannedPackages);
}

void SettingsEditor::startEditing() {
    // pull from SettingsManager
    m_savedSettings = SettingsManager::instance().getSettings();
    m_editSettings = m_savedSettings;
    m_isDirty = false;

    // populate persistent buffers
    auto fillBuf = [](std::array<char, 1024>& buf, const std::filesystem::path& p) {
        std::string s = p.string();
        std::strncpy(buf.data(), s.c_str(), buf.size() - 1);
        buf[buf.size() - 1] = '\0';
    };

    fillBuf(m_bufDefaultProjectPath, m_editSettings.defaultProjectPath);
    fillBuf(m_bufGameDataPath, m_editSettings.gameDataPath);

    rescanGameDataForFallback();
    m_selCategory = "General";
}

void SettingsEditor::revertChanges() {
    m_editSettings = m_savedSettings;
    m_isDirty = false;
    // restore buffers
    std::strncpy(m_bufDefaultProjectPath.data(),
                 m_savedSettings.defaultProjectPath.string().c_str(),
                 m_bufDefaultProjectPath.size() - 1);
    m_bufDefaultProjectPath[m_bufDefaultProjectPath.size() - 1] = '\0';

    std::strncpy(m_bufGameDataPath.data(),
                 m_savedSettings.gameDataPath.string().c_str(),
                 m_bufGameDataPath.size() - 1);
    m_bufGameDataPath[m_bufGameDataPath.size() - 1] = '\0';

    rescanGameDataForFallback();
}

void SettingsEditor::applyChanges() {
    // Update any fields that may not be in sync (buffers -> paths)
    m_editSettings.defaultProjectPath = std::string(m_bufDefaultProjectPath.data());
    m_editSettings.gameDataPath = std::string(m_bufGameDataPath.data());
    if (m_editSettings.gameDataPath != m_lastScannedGameDataPath) {
        rescanGameDataForFallback();
    }
    m_editSettings.iconFallback.order = m_displayFallbackOrder;

    const bool iconSettingsChanged =
        (m_editSettings.iconFallback != m_savedSettings.iconFallback) ||
        (m_editSettings.gameDataPath != m_savedSettings.gameDataPath);

    SettingsManager::instance().setSettings(m_editSettings);
    SettingsManager::instance().save();

    if (iconSettingsChanged) {
        IconCache::instance().updateSettings(m_editSettings.iconFallback, m_scannedPackages);
    }

    FontRegistry::instance().setUiFontByName(m_editSettings.fontName);
    ImGui::GetStyle()._NextFrameFontSizeBase = m_editSettings.fontSize;
    // update saved copy + dirty flag
    m_savedSettings = m_editSettings;
    m_isDirty = false;
}