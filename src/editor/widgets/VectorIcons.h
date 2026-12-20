#ifndef VECTORICONS_H
#define VECTORICONS_H

#include <string_view>

#include "imgui.h"
#include "core/graph/NodeLayout.h"

namespace ui_icons {

enum class ChevronDir {
    Left,
    Right,
    Up,
    Down
};

// Pure ImDrawList vector primitives (zero font symbol / Unicode dingbat dependencies).
void drawCheckmark(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness = 1.8f);
void drawWarningTriangle(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness = 1.5f);
void drawErrorCircle(ImDrawList* dl, ImVec2 center, float size, ImU32 color);
void drawInfoCircle(ImDrawList* dl, ImVec2 center, float size, ImU32 color);
void drawBell(ImDrawList* dl, ImVec2 center, float size, ImU32 color, bool filled = false, float thickness = 1.4f);
void drawSpinner(ImDrawList* dl, ImVec2 center, float radius, ImU32 color, float angleRad, float thickness = 1.8f);
void drawBottleneckGlyph(ImDrawList* dl, ImVec2 center, float size, ImU32 color);
void drawStar(ImDrawList* dl, ImVec2 center, float radius, ImU32 color, bool filled, float thickness = 1.4f);
void drawCloseCross(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness = 1.5f);
void drawChevron(ImDrawList* dl, ImVec2 center, float size, ImU32 color, ChevronDir dir, float thickness = 1.5f);
void drawSearchMagnifier(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness = 1.5f);
void drawMuteGlyph(ImDrawList* dl, ImVec2 center, float size, ImU32 color, bool muted, float thickness = 1.5f);
void drawStatusDot(ImDrawList* dl, ImVec2 center, float radius, ImU32 color);

// Node-card pin socket shapes, vector constraint glyphs, and virtual terminal direction glyphs (REV-5, ADD-10).
void drawPinSocket(ImDrawList* dl, ImVec2 center, float radius, PinSocketShape shape,
                   ImU32 color, ImU32 bgFill, float thickness = 1.6f);
void drawConstraintGlyph(ImDrawList* dl, ImVec2 center, float size, ConstraintGlyphKind kind,
                         ImU32 color, bool bottlenecked = false, ImU32 bottleneckRingColor = 0);
void drawTerminalDirectionGlyph(ImDrawList* dl, ImVec2 center, float size, bool isSource,
                                ImU32 color, float thickness = 1.6f);

// Subgraph container glyph (stacked layers), Boundary Portal arrow glyph (->[ / ]->),
// and dashed rounded rectangle border (Subgraphs spec §4.2, §4.3).
void drawSubgraphGlyph(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness = 1.5f);
void drawPortalDirectionGlyph(ImDrawList* dl, ImVec2 center, float size, bool isIncoming,
                              ImU32 color, float thickness = 1.6f);
void drawDashedRoundedRect(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 color,
                           float rounding = 5.0f, float thickness = 1.3f,
                           float dashLen = 5.0f, float gapLen = 3.5f);

// Parses "#RRGGBB" or "#RRGGBBAA" CSS hex colors into ImVec4 [0..1]. Returns false on invalid syntax.
bool parseHexColor(std::string_view hex, ImVec4& outColor);
// Returns high-contrast foreground text color (dark or light) for a given badge background color.
ImVec4 contrastingTextColor(const ImVec4& bgColor);

// Inline ImGui icon button helpers with proper hover/active chrome.
bool starToggleButton(const char* id, bool active, float buttonSize, ImU32 activeColor, ImU32 inactiveColor);
bool closeIconButton(const char* id, float buttonSize, ImU32 color);
bool muteToggleButton(const char* id, bool muted, float buttonSize, ImU32 mutedColor, ImU32 activeColor);

} // namespace ui_icons

#endif // VECTORICONS_H
