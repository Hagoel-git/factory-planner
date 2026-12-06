#ifndef VECTORICONS_H
#define VECTORICONS_H

#include "imgui.h"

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
void drawBottleneckGlyph(ImDrawList* dl, ImVec2 center, float size, ImU32 color);
void drawStar(ImDrawList* dl, ImVec2 center, float radius, ImU32 color, bool filled, float thickness = 1.4f);
void drawCloseCross(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness = 1.5f);
void drawChevron(ImDrawList* dl, ImVec2 center, float size, ImU32 color, ChevronDir dir, float thickness = 1.5f);
void drawSearchMagnifier(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness = 1.5f);
void drawMuteGlyph(ImDrawList* dl, ImVec2 center, float size, ImU32 color, bool muted, float thickness = 1.5f);
void drawStatusDot(ImDrawList* dl, ImVec2 center, float radius, ImU32 color);

// Inline ImGui icon button helpers with proper hover/active chrome.
bool starToggleButton(const char* id, bool active, float buttonSize, ImU32 activeColor, ImU32 inactiveColor);
bool closeIconButton(const char* id, float buttonSize, ImU32 color);
bool muteToggleButton(const char* id, bool muted, float buttonSize, ImU32 mutedColor, ImU32 activeColor);

} // namespace ui_icons

#endif // VECTORICONS_H
