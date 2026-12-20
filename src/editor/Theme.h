#ifndef THEME_H
#define THEME_H

#include "imgui.h"
#include <array>
#include <cstddef>
#include <string_view>

namespace theme {

struct ThemePalette {
    bool isDark = true;

    // Core workbench surfaces
    ImVec4 canvasBg;
    ImVec4 gridLine;
    ImVec4 panelBg;
    ImVec4 sidebarBg;
    ImVec4 statusBarBg;
    ImVec4 headerBg;
    ImVec4 border;
    ImVec4 borderStrong;

    // Interactive states & accents
    ImVec4 accent;
    ImVec4 accentHover;
    ImVec4 accentActive;
    ImVec4 hover;
    ImVec4 selection;
    ImVec4 selectionBg;
    ImVec4 frameBg;
    ImVec4 frameBgHover;
    ImVec4 frameBgActive;
    ImVec4 buttonBg;
    ImVec4 buttonHover;
    ImVec4 buttonActive;

    // Typography
    ImVec4 textPrimary;
    ImVec4 textMuted;
    ImVec4 textDisabled;

    // Node card surfaces (node editor)
    ImVec4 nodeBg;
    ImVec4 nodeHeaderBg;
    ImVec4 nodeBorder;
    ImVec4 nodeHoverBorder;
    ImVec4 nodeSelectedBorder;
    ImVec4 linkHoverBorder;
    ImVec4 linkSelectedBorder;
    ImVec4 selectionRectFill;
    ImVec4 selectionRectBorder;
    ImVec4 flowColor;
    ImVec4 flowMarkerColor;
    ImVec4 linkLabelBg;
    ImVec4 linkLabelBorder;
    ImVec4 linkLabelText;
    ImVec4 linkLabelHoverBg;
    ImVec4 linkLabelHoverBorder;
    ImVec4 waypointHandle;
    ImVec4 waypointHandleBorder;
    ImVec4 waypointHandleHover;
    ImVec4 waypointHandleSelected;

    // Semantic statuses & formulas
    ImVec4 statusOk;
    ImVec4 statusInfo;
    ImVec4 statusWarning;
    ImVec4 statusBottleneck;
    ImVec4 statusError;
    ImVec4 statusMuted;
    ImVec4 starPreferred;
    ImVec4 formulaBorder;
    ImVec4 formulaPreview;
    ImVec4 formulaBadge;

    // Pin sockets, constraint glyphs & virtual terminals (REV-5, ADD-6, ADD-10)
    ImVec4 pinUnconnectedInput;
    ImVec4 pinUnconnectedOutput;
    ImVec4 pinExcess;
    ImVec4 pinWiredNeutral;
    ImVec4 pinIconFrameNeutral;
    ImVec4 glyphTarget;
    ImVec4 glyphLimit;
    ImVec4 glyphLimitActive;
    ImVec4 glyphPush;
    ImVec4 pinCompatGlow;
    ImVec4 terminalSourceBg;
    ImVec4 terminalSourceAccent;
    ImVec4 terminalSinkBg;
    ImVec4 terminalSinkAccent;

    // Subgraph cards & boundary portals (Subgraphs spec §4.1)
    ImVec4 subgraphBg;
    ImVec4 subgraphHeaderBg;
    ImVec4 subgraphBorder;
    ImVec4 subgraphStackedBorder;
    ImVec4 portalBg;
    ImVec4 portalBorder;
    ImVec4 portalIncomingAccent;
    ImVec4 portalOutgoingAccent;

    // Base geometry tokens (unscaled, 1.0x DPI)
    float windowRounding = 0.0f;
    float frameRounding = 3.0f;
    float popupRounding = 4.0f;
    float tabRounding = 3.0f;
    float windowBorderSize = 1.0f;
    float frameBorderSize = 0.0f;
    float scrollbarSize = 10.0f;
    float tabBarOverlineSize = 2.0f;
    ImVec2 itemSpacing = ImVec2(8.0f, 5.0f);
    ImVec2 framePadding = ImVec2(6.0f, 4.0f);
};

// Returns the VS Code Dark+ or Light+ palette matching themeName ("Dark" / "Light").
const ThemePalette& getThemePalette(std::string_view themeName);

// Returns the palette for the currently configured SettingsManager theme.
const ThemePalette& getActiveThemePalette();

// Resets ImGuiStyle to base unscaled geometry, applies palette colors, scales sizes by
// dpiScale, and configures ImGui 1.92 dynamic font DPI scaling.
void applyImGuiTheme(const ThemePalette& palette, float dpiScale, float fontSizeBase);

// Applies canvas/node/link palette colors to the currently bound ax::NodeEditor context.
void applyNodeEditorTheme(const ThemePalette& palette);

// Curated 8-color accent palette for Subgraph Cards (Subgraphs spec §4.1).
// Stored as short preset keys ("", "blue", "teal", "green", "amber", "orange", "rose", "purple")
// or custom "#RRGGBB" hex strings so Dark+ / Light+ luminance adapts automatically.
struct SubgraphAccentPreset {
    const char* key;
    const char* label;
    ImVec4 darkColor;
    ImVec4 lightColor;
};

inline constexpr size_t kSubgraphAccentPresetCount = 8;

const std::array<SubgraphAccentPreset, kSubgraphAccentPresetCount>& getSubgraphAccentPresets();

// Resolves a Subgraph::accent_color spec (preset key, "#RRGGBB", or empty default) to a theme-adapted color.
ImVec4 resolveSubgraphAccentColor(const ThemePalette& palette, std::string_view accentSpec);

} // namespace theme

#endif // THEME_H
