#include "editor/Theme.h"

#include "editor/widgets/VectorIcons.h"
#include "imgui_node_editor.h"
#include "services/SettingsManager.h"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace ed = ax::NodeEditor;

namespace theme {
namespace {

constexpr ImVec4 rgbaHex(unsigned int rgb, float alpha = 1.0f) {
    const float r = static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f;
    const float g = static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f;
    const float b = static_cast<float>(rgb & 0xFFu) / 255.0f;
    return ImVec4(r, g, b, alpha);
}

ThemePalette makeDarkPalette() {
    ThemePalette p;
    p.isDark = true;

    p.canvasBg            = rgbaHex(0x18181B, 1.00f);
    p.gridLine            = rgbaHex(0x26272B, 1.00f);
    p.panelBg             = rgbaHex(0x1E1E1E, 1.00f);
    p.sidebarBg           = rgbaHex(0x252526, 1.00f);
    p.statusBarBg         = rgbaHex(0x252526, 1.00f);
    p.headerBg            = rgbaHex(0x2D2D30, 1.00f);
    p.border              = rgbaHex(0x2D2D30, 1.00f);
    p.borderStrong        = rgbaHex(0x3E3E42, 1.00f);

    p.accent              = rgbaHex(0x007ACC, 1.00f);
    p.accentHover         = rgbaHex(0x1C97EA, 1.00f);
    p.accentActive        = rgbaHex(0x0062A3, 1.00f);
    p.hover               = rgbaHex(0x3794FF, 1.00f);
    p.selection           = rgbaHex(0xF59E0B, 1.00f);
    p.selectionBg         = rgbaHex(0x094771, 1.00f);

    p.frameBg             = rgbaHex(0x2D2D30, 1.00f);
    p.frameBgHover        = rgbaHex(0x37373D, 1.00f);
    p.frameBgActive       = rgbaHex(0x3F3F46, 1.00f);
    p.buttonBg            = rgbaHex(0x333337, 1.00f);
    p.buttonHover         = rgbaHex(0x3E3E45, 1.00f);
    p.buttonActive        = rgbaHex(0x007ACC, 1.00f);

    p.textPrimary         = rgbaHex(0xCCCCCC, 1.00f);
    p.textMuted           = rgbaHex(0x858585, 1.00f);
    p.textDisabled        = rgbaHex(0x6E6E6E, 1.00f);

    p.nodeBg              = rgbaHex(0x26272B, 0.92f);
    p.nodeHeaderBg        = rgbaHex(0x2F3137, 1.00f);
    p.nodeBorder          = rgbaHex(0x3E4047, 1.00f);
    p.nodeHoverBorder     = rgbaHex(0x3B82F6, 1.00f);
    p.nodeSelectedBorder  = rgbaHex(0xF59E0B, 1.00f);
    p.linkHoverBorder     = rgbaHex(0x3794FF, 1.00f);
    p.linkSelectedBorder  = rgbaHex(0xE5A93C, 1.00f);
    p.selectionRectFill   = rgbaHex(0x007ACC, 0.22f);
    p.selectionRectBorder = rgbaHex(0x3794FF, 0.72f);
    p.flowColor           = rgbaHex(0xF59E0B, 0.92f);
    p.flowMarkerColor     = rgbaHex(0xFBBF24, 1.00f);
    p.linkLabelBg             = rgbaHex(0x1E1E22, 0.88f);
    p.linkLabelBorder         = rgbaHex(0x3E4047, 0.95f);
    p.linkLabelText           = rgbaHex(0xE2E2E6, 1.00f);
    p.linkLabelHoverBg        = rgbaHex(0x252A34, 0.96f);
    p.linkLabelHoverBorder    = p.linkHoverBorder;
    p.waypointHandle          = rgbaHex(0xD4D4D8, 1.00f);
    p.waypointHandleBorder    = p.linkHoverBorder;
    p.waypointHandleHover     = rgbaHex(0x60A5FA, 1.00f);
    p.waypointHandleSelected  = rgbaHex(0xF59E0B, 1.00f);

    p.statusOk            = rgbaHex(0x3FB950, 1.00f);
    p.statusInfo          = rgbaHex(0x3794FF, 1.00f);
    p.statusWarning       = rgbaHex(0xE5A93C, 1.00f);
    p.statusBottleneck    = rgbaHex(0xF97316, 1.00f);
    p.statusError         = rgbaHex(0xF14C4C, 1.00f);
    p.statusMuted         = rgbaHex(0x858585, 1.00f);
    p.starPreferred       = rgbaHex(0xE5A93C, 1.00f);
    p.formulaBorder       = rgbaHex(0x3794FF, 0.92f);
    p.formulaPreview      = rgbaHex(0x6CB6FF, 1.00f);
    p.formulaBadge        = rgbaHex(0x6CB6FF, 0.85f);

    p.pinUnconnectedInput  = rgbaHex(0xE05A5A, 1.00f);
    p.pinUnconnectedOutput = rgbaHex(0x3FB950, 1.00f);
    p.pinExcess            = rgbaHex(0xE5A93C, 1.00f);
    p.pinWiredNeutral      = rgbaHex(0x7D828E, 1.00f);
    p.pinIconFrameNeutral  = rgbaHex(0x3E4047, 1.00f);
    p.glyphTarget          = rgbaHex(0x3794FF, 1.00f);
    p.glyphLimit           = rgbaHex(0x9A9CA4, 1.00f);
    p.glyphLimitActive     = rgbaHex(0xE5A93C, 1.00f);
    p.glyphPush            = rgbaHex(0x3FB950, 1.00f);
    p.pinCompatGlow        = rgbaHex(0x3794FF, 1.00f);
    p.terminalSourceBg     = rgbaHex(0x222A2E, 0.94f);
    p.terminalSourceAccent = rgbaHex(0x38BDF8, 1.00f);
    p.terminalSinkBg       = rgbaHex(0x222D25, 0.94f);
    p.terminalSinkAccent   = rgbaHex(0x3FB950, 1.00f);

    p.subgraphBg            = rgbaHex(0x21242C, 0.95f);
    p.subgraphHeaderBg      = rgbaHex(0x2A2E38, 1.00f);
    p.subgraphBorder        = rgbaHex(0x464B58, 1.00f);
    p.subgraphStackedBorder = rgbaHex(0x363A46, 0.92f);
    p.portalBg              = rgbaHex(0x21252D, 0.94f);
    p.portalBorder          = rgbaHex(0x4C5262, 0.90f);
    p.portalIncomingAccent  = rgbaHex(0x38BDF8, 1.00f);
    p.portalOutgoingAccent  = rgbaHex(0x3FB950, 1.00f);

    return p;
}

ThemePalette makeLightPalette() {
    ThemePalette p;
    p.isDark = false;

    p.canvasBg            = rgbaHex(0xF5F6F8, 1.00f);
    p.gridLine            = rgbaHex(0xE3E6EC, 1.00f);
    p.panelBg             = rgbaHex(0xFFFFFF, 1.00f);
    p.sidebarBg           = rgbaHex(0xF3F3F3, 1.00f);
    p.statusBarBg         = rgbaHex(0xF3F3F3, 1.00f);
    p.headerBg            = rgbaHex(0xE8E8E8, 1.00f);
    p.border              = rgbaHex(0xE0E0E0, 1.00f);
    p.borderStrong        = rgbaHex(0xC8CCD4, 1.00f);

    p.accent              = rgbaHex(0x0066B8, 1.00f);
    p.accentHover         = rgbaHex(0x005A9E, 1.00f);
    p.accentActive        = rgbaHex(0x004578, 1.00f);
    p.hover               = rgbaHex(0x0066B8, 1.00f);
    p.selection           = rgbaHex(0xD97706, 1.00f);
    p.selectionBg         = rgbaHex(0xD6EBFF, 1.00f);

    p.frameBg             = rgbaHex(0xEFEFEF, 1.00f);
    p.frameBgHover        = rgbaHex(0xE4E6EA, 1.00f);
    p.frameBgActive       = rgbaHex(0xD6DCE6, 1.00f);
    p.buttonBg            = rgbaHex(0xE8E8E8, 1.00f);
    p.buttonHover         = rgbaHex(0xDCDFE6, 1.00f);
    p.buttonActive        = rgbaHex(0xC7D9EC, 1.00f);

    p.textPrimary         = rgbaHex(0x1F1F1F, 1.00f);
    p.textMuted           = rgbaHex(0x616161, 1.00f);
    p.textDisabled        = rgbaHex(0x909090, 1.00f);

    p.nodeBg              = rgbaHex(0xFFFFFF, 0.96f);
    p.nodeHeaderBg        = rgbaHex(0xF0F2F5, 1.00f);
    p.nodeBorder          = rgbaHex(0xD0D4DC, 1.00f);
    p.nodeHoverBorder     = rgbaHex(0x0066B8, 1.00f);
    p.nodeSelectedBorder  = rgbaHex(0xD97706, 1.00f);
    p.linkHoverBorder     = rgbaHex(0x0066B8, 1.00f);
    p.linkSelectedBorder  = rgbaHex(0xC87A00, 1.00f);
    p.selectionRectFill   = rgbaHex(0x0066B8, 0.16f);
    p.selectionRectBorder = rgbaHex(0x0066B8, 0.65f);
    p.flowColor           = rgbaHex(0xD97706, 0.90f);
    p.flowMarkerColor     = rgbaHex(0xEA580C, 1.00f);
    p.linkLabelBg             = rgbaHex(0xFFFFFF, 0.92f);
    p.linkLabelBorder         = rgbaHex(0xC8CCD4, 0.95f);
    p.linkLabelText           = rgbaHex(0x1F1F1F, 1.00f);
    p.linkLabelHoverBg        = rgbaHex(0xEBF4FF, 0.98f);
    p.linkLabelHoverBorder    = p.linkHoverBorder;
    p.waypointHandle          = rgbaHex(0xFFFFFF, 1.00f);
    p.waypointHandleBorder    = p.linkHoverBorder;
    p.waypointHandleHover     = rgbaHex(0x007ACC, 1.00f);
    p.waypointHandleSelected  = rgbaHex(0xD97706, 1.00f);

    p.statusOk            = rgbaHex(0x107C10, 1.00f);
    p.statusInfo          = rgbaHex(0x0066B8, 1.00f);
    p.statusWarning       = rgbaHex(0xC87A00, 1.00f);
    p.statusBottleneck    = rgbaHex(0xD9531E, 1.00f);
    p.statusError         = rgbaHex(0xD13438, 1.00f);
    p.statusMuted         = rgbaHex(0x6B6B6B, 1.00f);
    p.starPreferred       = rgbaHex(0xC87A00, 1.00f);
    p.formulaBorder       = rgbaHex(0x0066B8, 0.92f);
    p.formulaPreview      = rgbaHex(0x005A9E, 1.00f);
    p.formulaBadge        = rgbaHex(0x0066B8, 0.85f);

    p.pinUnconnectedInput  = rgbaHex(0xD13438, 1.00f);
    p.pinUnconnectedOutput = rgbaHex(0x107C10, 1.00f);
    p.pinExcess            = rgbaHex(0xC87A00, 1.00f);
    p.pinWiredNeutral      = rgbaHex(0x767C89, 1.00f);
    p.pinIconFrameNeutral  = rgbaHex(0xC8CCD4, 1.00f);
    p.glyphTarget          = rgbaHex(0x0066B8, 1.00f);
    p.glyphLimit           = rgbaHex(0x6E737E, 1.00f);
    p.glyphLimitActive     = rgbaHex(0xC87A00, 1.00f);
    p.glyphPush            = rgbaHex(0x107C10, 1.00f);
    p.pinCompatGlow        = rgbaHex(0x0066B8, 1.00f);
    p.terminalSourceBg     = rgbaHex(0xEDF7FC, 0.97f);
    p.terminalSourceAccent = rgbaHex(0x0284C7, 1.00f);
    p.terminalSinkBg       = rgbaHex(0xEEF8F0, 0.97f);
    p.terminalSinkAccent   = rgbaHex(0x107C10, 1.00f);

    p.subgraphBg            = rgbaHex(0xF7F9FC, 0.97f);
    p.subgraphHeaderBg      = rgbaHex(0xEAEFF6, 1.00f);
    p.subgraphBorder        = rgbaHex(0xBFC7D4, 1.00f);
    p.subgraphStackedBorder = rgbaHex(0xCFD6E2, 0.95f);
    p.portalBg              = rgbaHex(0xF3F6FA, 0.97f);
    p.portalBorder          = rgbaHex(0xB8C2D1, 0.95f);
    p.portalIncomingAccent  = rgbaHex(0x0284C7, 1.00f);
    p.portalOutgoingAccent  = rgbaHex(0x107C10, 1.00f);

    return p;
}

} // namespace

const ThemePalette& getThemePalette(std::string_view themeName) {
    static const ThemePalette kDark = makeDarkPalette();
    static const ThemePalette kLight = makeLightPalette();
    return (themeName == "Light") ? kLight : kDark;
}

const ThemePalette& getActiveThemePalette() {
    return getThemePalette(SettingsManager::instance().getSettings().themeName);
}

void applyImGuiTheme(const ThemePalette& p, float dpiScale, float fontSizeBase) {
    if (ImGui::GetCurrentContext() == nullptr) {
        return;
    }

    const float clampedScale = std::clamp(std::isfinite(dpiScale) ? dpiScale : 1.0f, 0.5f, 4.0f);
    const float clampedFontSize = std::clamp(std::isfinite(fontSizeBase) ? fontSizeBase : 18.0f, 8.0f, 48.0f);

    // Reset style cleanly so repeated ScaleAllSizes() calls never compound.
    ImGuiStyle style;
    if (p.isDark) {
        ImGui::StyleColorsDark(&style);
    } else {
        ImGui::StyleColorsLight(&style);
    }

    // Geometry tokens (base 1.0x DPI)
    style.WindowRounding     = p.windowRounding;
    style.ChildRounding      = p.frameRounding;
    style.FrameRounding      = p.frameRounding;
    style.PopupRounding      = p.popupRounding;
    style.ScrollbarRounding  = p.frameRounding;
    style.GrabRounding       = p.frameRounding;
    style.TabRounding        = p.tabRounding;
    style.WindowBorderSize   = p.windowBorderSize;
    style.ChildBorderSize    = 1.0f;
    style.PopupBorderSize    = 1.0f;
    style.FrameBorderSize    = p.frameBorderSize;
    style.TabBorderSize      = 0.0f;
    style.TabBarBorderSize   = 1.0f;
    style.TabBarOverlineSize = p.tabBarOverlineSize;
    style.ScrollbarSize      = p.scrollbarSize;
    style.GrabMinSize        = 8.0f;
    style.WindowPadding      = ImVec2(8.0f, 8.0f);
    style.FramePadding       = p.framePadding;
    style.ItemSpacing        = p.itemSpacing;
    style.ItemInnerSpacing   = ImVec2(6.0f, 4.0f);
    style.IndentSpacing      = 16.0f;
    style.DockingSeparatorSize = 2.0f;
    style.WindowMenuButtonPosition = ImGuiDir_None;

    ImVec4* c = style.Colors;
    c[ImGuiCol_Text]                 = p.textPrimary;
    c[ImGuiCol_TextDisabled]         = p.textMuted;
    c[ImGuiCol_WindowBg]             = p.panelBg;
    c[ImGuiCol_ChildBg]              = ImVec4(p.panelBg.x, p.panelBg.y, p.panelBg.z, 0.0f);
    c[ImGuiCol_PopupBg]              = p.isDark ? rgbaHex(0x252526, 0.98f) : rgbaHex(0xFFFFFF, 0.98f);
    c[ImGuiCol_Border]               = p.border;
    c[ImGuiCol_BorderShadow]         = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);

    c[ImGuiCol_FrameBg]              = p.frameBg;
    c[ImGuiCol_FrameBgHovered]       = p.frameBgHover;
    c[ImGuiCol_FrameBgActive]        = p.frameBgActive;

    c[ImGuiCol_TitleBg]              = p.sidebarBg;
    c[ImGuiCol_TitleBgActive]        = p.sidebarBg;
    c[ImGuiCol_TitleBgCollapsed]     = p.sidebarBg;
    c[ImGuiCol_MenuBarBg]            = p.sidebarBg;

    c[ImGuiCol_ScrollbarBg]          = p.panelBg;
    c[ImGuiCol_ScrollbarGrab]        = p.isDark ? rgbaHex(0x424242, 0.90f) : rgbaHex(0xC2C2C2, 0.90f);
    c[ImGuiCol_ScrollbarGrabHovered] = p.isDark ? rgbaHex(0x555555, 1.00f) : rgbaHex(0xA6A6A6, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive]  = p.isDark ? rgbaHex(0x686868, 1.00f) : rgbaHex(0x888888, 1.00f);

    c[ImGuiCol_CheckMark]            = p.accent;
    c[ImGuiCol_SliderGrab]           = p.accent;
    c[ImGuiCol_SliderGrabActive]     = p.accentHover;

    c[ImGuiCol_Button]               = p.buttonBg;
    c[ImGuiCol_ButtonHovered]        = p.buttonHover;
    c[ImGuiCol_ButtonActive]         = p.buttonActive;

    c[ImGuiCol_Header]               = p.isDark ? rgbaHex(0x2A2D2E, 1.00f) : rgbaHex(0xE8EEF5, 1.00f);
    c[ImGuiCol_HeaderHovered]        = p.isDark ? rgbaHex(0x37373D, 1.00f) : rgbaHex(0xDCE6F2, 1.00f);
    c[ImGuiCol_HeaderActive]         = p.selectionBg;

    c[ImGuiCol_Separator]            = p.border;
    c[ImGuiCol_SeparatorHovered]     = p.accent;
    c[ImGuiCol_SeparatorActive]      = p.accentHover;

    c[ImGuiCol_ResizeGrip]           = ImVec4(p.borderStrong.x, p.borderStrong.y, p.borderStrong.z, 0.35f);
    c[ImGuiCol_ResizeGripHovered]    = p.accent;
    c[ImGuiCol_ResizeGripActive]     = p.accentHover;

    // Tabs: inactive sits on sidebarBg, active blends into panelBg with #007ACC / #0066B8 top overline
    c[ImGuiCol_Tab]                  = p.sidebarBg;
    c[ImGuiCol_TabHovered]           = p.isDark ? rgbaHex(0x2D2D30, 1.00f) : rgbaHex(0xE6E6E6, 1.00f);
    c[ImGuiCol_TabSelected]          = p.panelBg;
    c[ImGuiCol_TabSelectedOverline]  = p.accent;
    c[ImGuiCol_TabDimmed]            = p.sidebarBg;
    c[ImGuiCol_TabDimmedSelected]    = p.panelBg;
    c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(p.accent.x, p.accent.y, p.accent.z, 0.50f);

    c[ImGuiCol_DockingPreview]       = ImVec4(p.accent.x, p.accent.y, p.accent.z, 0.38f);
    c[ImGuiCol_DockingEmptyBg]       = p.canvasBg;

    c[ImGuiCol_TableHeaderBg]        = p.sidebarBg;
    c[ImGuiCol_TableBorderStrong]    = p.borderStrong;
    c[ImGuiCol_TableBorderLight]     = p.border;
    c[ImGuiCol_TableRowBg]           = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_TableRowBgAlt]        = p.isDark ? rgbaHex(0xFFFFFF, 0.025f) : rgbaHex(0x000000, 0.025f);

    c[ImGuiCol_TextSelectedBg]       = p.selectionBg;
    c[ImGuiCol_NavCursor]            = p.accent;
    c[ImGuiCol_ModalWindowDimBg]     = p.isDark ? ImVec4(0.0f, 0.0f, 0.0f, 0.55f) : ImVec4(0.0f, 0.0f, 0.0f, 0.25f);

    if (clampedScale != 1.0f) {
        style.ScaleAllSizes(clampedScale);
    }

    // ImGui 1.92 dynamic font rasterization: rasterize fonts crisply at round(fontSize * dpiScale).
    const float pixelFontSize = std::max(8.0f, std::round(clampedFontSize * clampedScale));
    style.FontSizeBase = clampedFontSize;
    style._NextFrameFontSizeBase = clampedFontSize;
    style.FontScaleDpi = pixelFontSize / clampedFontSize;

    ImGui::GetStyle() = style;
}

void applyNodeEditorTheme(const ThemePalette& p) {
    if (ed::GetCurrentEditor() == nullptr) {
        return;
    }
    auto& edStyle = ed::GetStyle();
    edStyle.Colors[ed::StyleColor_Bg]                = p.canvasBg;
    edStyle.Colors[ed::StyleColor_Grid]              = p.gridLine;
    edStyle.Colors[ed::StyleColor_NodeBg]            = p.nodeBg;
    edStyle.Colors[ed::StyleColor_NodeBorder]        = p.nodeBorder;
    edStyle.Colors[ed::StyleColor_HovNodeBorder]     = p.nodeHoverBorder;
    edStyle.Colors[ed::StyleColor_SelNodeBorder]     = p.nodeSelectedBorder;
    edStyle.Colors[ed::StyleColor_HovLinkBorder]     = p.linkHoverBorder;
    edStyle.Colors[ed::StyleColor_SelLinkBorder]     = p.linkSelectedBorder;
    edStyle.Colors[ed::StyleColor_NodeSelRect]       = p.selectionRectFill;
    edStyle.Colors[ed::StyleColor_NodeSelRectBorder] = p.selectionRectBorder;
    edStyle.Colors[ed::StyleColor_LinkSelRect]       = p.selectionRectFill;
    edStyle.Colors[ed::StyleColor_LinkSelRectBorder] = p.selectionRectBorder;
    edStyle.Colors[ed::StyleColor_Flow]                     = p.flowColor;
    edStyle.Colors[ed::StyleColor_FlowMarker]               = p.flowMarkerColor;
    edStyle.Colors[ed::StyleColor_LinkLabelBg]              = p.linkLabelBg;
    edStyle.Colors[ed::StyleColor_LinkLabelBorder]          = p.linkLabelBorder;
    edStyle.Colors[ed::StyleColor_LinkLabelText]            = p.linkLabelText;
    edStyle.Colors[ed::StyleColor_LinkLabelHoverBg]         = p.linkLabelHoverBg;
    edStyle.Colors[ed::StyleColor_LinkLabelHoverBorder]     = p.linkLabelHoverBorder;
    edStyle.Colors[ed::StyleColor_WaypointHandle]           = p.waypointHandle;
    edStyle.Colors[ed::StyleColor_WaypointHandleBorder]     = p.waypointHandleBorder;
    edStyle.Colors[ed::StyleColor_WaypointHandleHover]      = p.waypointHandleHover;
    edStyle.Colors[ed::StyleColor_WaypointHandleSelected]   = p.waypointHandleSelected;
}

const std::array<SubgraphAccentPreset, kSubgraphAccentPresetCount>& getSubgraphAccentPresets() {
    static const std::array<SubgraphAccentPreset, kSubgraphAccentPresetCount> kPresets = {{
        {"",       "Default", rgbaHex(0x007ACC, 1.00f), rgbaHex(0x0066B8, 1.00f)},
        {"blue",   "Blue",    rgbaHex(0x3B82F6, 1.00f), rgbaHex(0x2563EB, 1.00f)},
        {"teal",   "Teal",    rgbaHex(0x14B8A6, 1.00f), rgbaHex(0x0D9488, 1.00f)},
        {"green",  "Green",   rgbaHex(0x22C55E, 1.00f), rgbaHex(0x16A34A, 1.00f)},
        {"amber",  "Amber",   rgbaHex(0xF59E0B, 1.00f), rgbaHex(0xD97706, 1.00f)},
        {"orange", "Orange",  rgbaHex(0xF97316, 1.00f), rgbaHex(0xEA580C, 1.00f)},
        {"rose",   "Rose",    rgbaHex(0xF43F5E, 1.00f), rgbaHex(0xE11D48, 1.00f)},
        {"purple", "Purple",  rgbaHex(0xA855F7, 1.00f), rgbaHex(0x9333EA, 1.00f)},
    }};
    return kPresets;
}

ImVec4 resolveSubgraphAccentColor(const ThemePalette& palette, std::string_view accentSpec) {
    if (accentSpec.empty()) {
        return palette.accent;
    }

    auto iequals = [](std::string_view a, std::string_view b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) {
                return false;
            }
        }
        return true;
    };

    if (iequals(accentSpec, "default")) {
        return palette.accent;
    }

    for (const auto& preset : getSubgraphAccentPresets()) {
        if (preset.key[0] != '\0' && iequals(accentSpec, preset.key)) {
            return palette.isDark ? preset.darkColor : preset.lightColor;
        }
    }

    ImVec4 customColor;
    if (ui_icons::parseHexColor(accentSpec, customColor)) {
        customColor.w = 1.0f;
        return customColor;
    }

    return palette.accent;
}

} // namespace theme
