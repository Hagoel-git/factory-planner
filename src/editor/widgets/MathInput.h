#ifndef MATHINPUT_H
#define MATHINPUT_H

#include "imgui.h"
#include "common/NumberFormat.h"
#include "core/data/GameDataV4.h"
#include "core/expr/UserMathExpr.h"

#include <optional>
#include <string>

struct MathEditSession {
    ImGuiID active_id = 0;
    std::string buffer;
    std::string original_formula;
    bool edited = false;
    ImGuiID swap_text_id = 0;
    bool swap_focus_next_frame = false;

    void clearActive() {
        active_id = 0;
        buffer.clear();
        original_formula.clear();
        edited = false;
    }

    void clear() {
        clearActive();
        swap_text_id = 0;
        swap_focus_next_frame = false;
    }
};

struct MathInputConfig {
    const char* label = "##math";
    float width = 0.0f; // >0 or <0 passes to SetNextItemWidth; 0 leaves caller width
    std::string stored_formula;
    std::string edit_formula;       // Optional override when entering edit mode (e.g. rate-unit-converted expr)
    std::string display_value_text; // Evaluated number text shown when unfocused
    std::string stored_error;       // Non-empty when stored_formula failed evaluation on load
    std::string placeholder;
    std::string preview_unit_suffix;
    expr::UserMathOptions eval_options;
    numfmt::DisplayPrecision display_precision = numfmt::DisplayPrecision::Auto;
    bool allow_empty = false;
    bool auto_focus = false;
    bool show_inline_preview = true;
    bool always_edit_mode = false;
    bool use_external_buffer = false;
    char* external_buf = nullptr;
    size_t external_buf_size = 0;
};

struct MathInputResult {
    bool active = false;
    bool activated = false;
    bool text_changed = false;
    bool valid = false;
    bool is_empty = false;
    bool is_formula = false;
    double value = 0.0;
    std::string current_text;
    std::string error;
    bool committed = false;
    bool enter_pressed = false;
    bool cancelled = false;
    bool deactivated = false;
    bool hovered = false;
    std::string tooltip_addition;
};

// Reusable formula-aware scalar text input (`ADD-4`).
// - Unfocused: renders formatted evaluated value in mathFont() with subtle `fx` badge when backed by a formula,
//   or raw invalid formula in mathItalicFont() with red border when `stored_error` is non-empty.
// - Focused: restores `edit_formula` / `stored_formula`, switches to mathItalicFont() + accent/error border
//   whenever the expression is a formula or invalid, and shows a live "= <value>" preview or error below.
MathInputResult drawMathInput(MathEditSession& session, const MathInputConfig& cfg);

struct MathScalarWidgetConfig {
    const char* label = "##val";
    gamedata::UiWidget widget = gamedata::UiWidget::Drag;
    bool is_int = false;
    float width = 0.0f;
    double current_value = 0.0;
    std::string stored_formula;
    bool has_stored_formula = false;
    std::string stored_error;
    bool has_min = false;
    bool has_max = false;
    double min_val = 0.0;
    double max_val = 0.0;
    double step = 1.0;
    float drag_speed = 0.25f;
    std::string display_format;
    std::string unit_suffix;
    numfmt::DisplayPrecision display_precision = numfmt::DisplayPrecision::Auto;
    std::string base_tooltip;
    bool in_node_body = false;
};

struct MathScalarWidgetResult {
    bool is_text_mode = false;
    bool activated = false;
    bool live_changed = false;     // Live valid value/formula update while dragging or typing
    bool committed = false;        // Final valid commit (Enter, deactivation after edit, drag release, or stepper click)
    bool discrete_commit = false;  // True for instant stepper -/+ button commit
    bool cancelled = false;        // User cancelled text edit (Escape or deactivated with invalid text)
    bool deactivated = false;
    bool active = false;
    double value = 0.0;
    std::string formula;
    std::string hovered_tooltip;   // Populated when any sub-item is hovered
};

// Shared wrapper for `Input`, `Drag`, `Slider`, and `Stepper` numeric/int parameters & globals.
// Uses ImGuiSliderFlags_NoInput on Drag/Slider so ImGui's sscanf editor never intercepts clicks;
// Ctrl+Click, double-click, clean single-click on Drag/Stepper, or keyboard Nav PreferInput swaps
// inline into `drawMathInput`. Dragging scrubs numerically and commits ONE formula on release.
MathScalarWidgetResult drawMathScalarWidget(MathEditSession& session, const MathScalarWidgetConfig& cfg);

// Formats a hover tooltip suffix describing a stored formula or invalid formula diagnostic.
std::string buildFormulaTooltipSuffix(std::string_view storedFormula, std::string_view storedError);

#endif // MATHINPUT_H
