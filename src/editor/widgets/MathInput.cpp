#define IMGUI_DEFINE_MATH_OPERATORS
#include "editor/widgets/MathInput.h"

#include "imgui_internal.h"
#include "services/FontRegistry.h"
#include "services/SettingsManager.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

namespace {

bool isDarkTheme() {
    return SettingsManager::instance().getSettings().themeName == "Dark";
}

ImVec4 formulaAccentBorderColor() {
    return isDarkTheme()
        ? ImVec4(0.32f, 0.64f, 0.98f, 0.92f)
        : ImVec4(0.12f, 0.46f, 0.84f, 0.92f);
}

ImVec4 formulaErrorBorderColor() {
    return isDarkTheme()
        ? ImVec4(0.92f, 0.30f, 0.30f, 0.95f)
        : ImVec4(0.80f, 0.16f, 0.16f, 0.95f);
}

ImVec4 formulaErrorTextColor() {
    return isDarkTheme()
        ? ImVec4(0.98f, 0.44f, 0.44f, 1.0f)
        : ImVec4(0.76f, 0.14f, 0.14f, 1.0f);
}

ImVec4 formulaPreviewTextColor() {
    return isDarkTheme()
        ? ImVec4(0.54f, 0.82f, 0.98f, 1.0f)
        : ImVec4(0.10f, 0.42f, 0.74f, 1.0f);
}

ImU32 formulaBadgeColor() {
    return isDarkTheme()
        ? IM_COL32(110, 180, 248, 200)
        : IM_COL32(24, 102, 186, 200);
}

std::string formatPreviewNumber(
    double value,
    const expr::UserMathOptions& opts,
    numfmt::DisplayPrecision precision,
    const std::string& unitSuffix) {
    if (opts.si_unit.has_value()) {
        return numfmt::formatSiScaled(value, *opts.si_unit, precision).combined();
    }
    std::string out = opts.integer_mode
        ? expr::formatNumberAsFormula(value, true)
        : numfmt::formatNumber(value, precision);
    if (!unitSuffix.empty()) {
        if (unitSuffix != "%" && unitSuffix.front() != '/') {
            out += ' ';
        }
        out += unitSuffix;
    }
    return out;
}

std::string formatUnfocusedScalar(double value, bool isInt, const std::string& displayFormat,
                                  numfmt::DisplayPrecision precision) {
    if (isInt) {
        return std::to_string(std::llround(value));
    }
    if (!displayFormat.empty() && !numfmt::isPlainNumericFormatSpec(displayFormat)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), displayFormat.c_str(), value);
        return buf;
    }
    return numfmt::formatNumber(value, precision);
}

void drawFormulaBadgeOverlay(ImVec2 rectMin, ImVec2 rectMax) {
    const float w = rectMax.x - rectMin.x;
    const float h = rectMax.y - rectMin.y;
    if (w < 18.0f || h < 10.0f) {
        return;
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!dl) {
        return;
    }
    const ImU32 col = formulaBadgeColor();
    if (w >= 54.0f) {
        ImFont* italicFont = FontRegistry::resolveMathItalicFont();
        const float badgeSize = std::max(9.0f, ImGui::GetFontSize() * 0.78f);
        const char* tag = "fx";
        ImVec2 tagSize = italicFont
            ? italicFont->CalcTextSizeA(badgeSize, FLT_MAX, 0.0f, tag)
            : ImGui::CalcTextSize(tag);
        const ImVec2 pos(rectMax.x - tagSize.x - 4.0f,
                         rectMin.y + (h - tagSize.y) * 0.5f);
        dl->AddText(italicFont, badgeSize, pos, col, tag);
    } else {
        // Subtle corner indicator on very narrow widgets so text is never obscured.
        dl->AddCircleFilled(ImVec2(rectMax.x - 4.5f, rectMin.y + 4.5f), 2.2f, col);
    }
}

void drawErrorBorderOverlay(ImVec2 rectMin, ImVec2 rectMax) {
    if (ImDrawList* dl = ImGui::GetWindowDrawList()) {
        dl->AddRect(rectMin, rectMax, ImGui::GetColorU32(formulaErrorBorderColor()),
                    ImGui::GetStyle().FrameRounding, 0, 1.5f);
    }
}

std::string combineTooltips(const std::string& base, const std::string& extra) {
    if (base.empty()) return extra;
    if (extra.empty()) return base;
    return base + "\n" + extra;
}

void emitWidgetTooltip(const std::string& tooltip, bool inNodeBody) {
    if (tooltip.empty() || inNodeBody) {
        return;
    }
    ImGui::SetTooltip("%s", tooltip.c_str());
}

struct EvalCheck {
    bool valid = false;
    bool is_empty = false;
    bool is_formula = false;
    double value = 0.0;
    std::string trimmed;
    std::string error;
};

EvalCheck evaluateBuffer(std::string_view raw, const expr::UserMathOptions& opts, bool allowEmpty) {
    EvalCheck out;
    out.trimmed = expr::trimMathExpr(raw);
    if (out.trimmed.empty()) {
        out.is_empty = true;
        out.valid = allowEmpty;
        if (!allowEmpty) {
            out.error = "value is required";
        }
        return out;
    }
    const expr::UserMathEvalResult evalRes = expr::evalUserMathExpr(out.trimmed, opts);
    out.valid = evalRes.ok;
    out.value = evalRes.value;
    out.is_formula = evalRes.is_formula;
    out.error = evalRes.error;
    return out;
}

} // namespace

std::string buildFormulaTooltipSuffix(std::string_view storedFormula, std::string_view storedError) {
    if (!storedError.empty()) {
        std::string out = "Invalid formula: ";
        out += storedError;
        if (!storedFormula.empty()) {
            out += "\nExpression: ";
            out += storedFormula;
        }
        return out;
    }
    if (expr::isMathFormula(storedFormula)) {
        return "Formula: = " + expr::trimMathExpr(storedFormula);
    }
    return {};
}

MathInputResult drawMathInput(MathEditSession& session, const MathInputConfig& cfg) {
    MathInputResult res;
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!win || !ctx) {
        return res;
    }

    const ImGuiID id = win->GetID(cfg.label);
    const std::string initialEditText = !cfg.edit_formula.empty()
        ? cfg.edit_formula
        : (!cfg.stored_formula.empty() ? cfg.stored_formula
                                       : (cfg.allow_empty ? std::string{} : cfg.display_value_text));

    bool isSessionOwner = (session.active_id == id);
    bool willActivateThisFrame = false;
    if (!isSessionOwner) {
        if (ctx->ActiveId == id || ctx->NavActivateId == id || cfg.auto_focus) {
            willActivateThisFrame = true;
        } else if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                   ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
            const float calcW = (cfg.width != 0.0f)
                ? ((cfg.width < 0.0f)
                       ? std::max(1.0f, ImGui::GetContentRegionAvail().x + cfg.width)
                       : cfg.width)
                : ImGui::CalcItemWidth();
            const ImVec2 pMin = win->DC.CursorPos;
            const ImVec2 pMax(pMin.x + calcW, pMin.y + ImGui::GetFrameHeight());
            if (ImGui::IsMouseHoveringRect(pMin, pMax)) {
                willActivateThisFrame = true;
            }
        }
    }

    const bool useExternal = cfg.use_external_buffer && cfg.external_buf != nullptr && cfg.external_buf_size > 1;
    const bool useEditBuffer = cfg.always_edit_mode || isSessionOwner || willActivateThisFrame;

    char stackBuf[256] = {};
    char* activeBuf = stackBuf;
    size_t activeBufSize = sizeof(stackBuf);

    if (useExternal) {
        activeBuf = cfg.external_buf;
        activeBufSize = cfg.external_buf_size;
        if (!isSessionOwner && willActivateThisFrame) {
            session.active_id = id;
            session.original_formula = cfg.stored_formula;
            session.buffer = cfg.external_buf;
            session.edited = false;
            isSessionOwner = true;
        }
    } else {
        if (!isSessionOwner && willActivateThisFrame) {
            session.active_id = id;
            session.original_formula = cfg.stored_formula;
            session.buffer = initialEditText;
            session.edited = false;
            isSessionOwner = true;
        }
        std::string sourceText;
        if (useEditBuffer) {
            sourceText = isSessionOwner ? session.buffer : initialEditText;
        } else if (ctx->InputTextDeactivatedState.ID == id &&
                   ctx->InputTextDeactivatedState.TextA.Data != nullptr) {
            // Preserve the deactivated buffer on the handoff frame so ImGui consumes
            // InputTextDeactivatedState cleanly without calling MarkItemEdited while
            // another InputText owns ActiveId.
            sourceText = ctx->InputTextDeactivatedState.TextA.Data;
        } else if (!cfg.stored_error.empty()) {
            sourceText = cfg.stored_formula;
        } else if (!cfg.display_value_text.empty()) {
            sourceText = cfg.display_value_text;
        } else {
            sourceText = cfg.stored_formula;
        }
        std::snprintf(stackBuf, sizeof(stackBuf), "%s", sourceText.c_str());
    }

    // Pre-evaluate for live font + border styling before drawing InputText.
    const EvalCheck preCheck = useEditBuffer
        ? evaluateBuffer(activeBuf, cfg.eval_options, cfg.allow_empty)
        : EvalCheck{};

    const bool hasStoredError = !cfg.stored_error.empty();
    const bool showInvalidStyle = useEditBuffer
        ? (!preCheck.valid && !preCheck.trimmed.empty())
        : hasStoredError;
    const bool showFormulaStyle = useEditBuffer
        ? (preCheck.is_formula || showInvalidStyle)
        : hasStoredError;

    ImFont* chosenFont = showFormulaStyle
        ? FontRegistry::resolveMathItalicFont()
        : FontRegistry::resolveMathFont();

    int pushedColors = 0;
    int pushedVars = 0;
    if (showInvalidStyle) {
        ImGui::PushStyleColor(ImGuiCol_Border, formulaErrorBorderColor());
        ++pushedColors;
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.5f);
        ++pushedVars;
    } else if (useEditBuffer && preCheck.is_formula) {
        ImGui::PushStyleColor(ImGuiCol_Border, formulaAccentBorderColor());
        ++pushedColors;
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.5f);
        ++pushedVars;
    }

    if (cfg.width != 0.0f) {
        ImGui::SetNextItemWidth(cfg.width);
    }
    if (cfg.auto_focus) {
        ImGui::SetKeyboardFocusHere();
    }

    bool textChanged = false;
    {
        ScopedFont fontScope(chosenFont);
        const ImGuiInputTextFlags flags = ImGuiInputTextFlags_AutoSelectAll;
        if (!cfg.placeholder.empty()) {
            textChanged = ImGui::InputTextWithHint(
                cfg.label, cfg.placeholder.c_str(), activeBuf, activeBufSize, flags);
        } else {
            textChanged = ImGui::InputText(cfg.label, activeBuf, activeBufSize, flags);
        }
    }

    if (pushedVars > 0) ImGui::PopStyleVar(pushedVars);
    if (pushedColors > 0) ImGui::PopStyleColor(pushedColors);

    const ImVec2 itemMin = ImGui::GetItemRectMin();
    const ImVec2 itemMax = ImGui::GetItemRectMax();

    const bool itemActive = ImGui::IsItemActive();
    const bool itemActivated = ImGui::IsItemActivated();
    const bool itemDeactivated = ImGui::IsItemDeactivated();
    const bool itemDeactivatedAfterEdit = ImGui::IsItemDeactivatedAfterEdit();
    const bool itemHovered = ImGui::IsItemHovered();
    const bool enterKey = ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter);
    const bool escKey = ImGui::IsKeyPressed(ImGuiKey_Escape);

    // Fallback: if activated via an unexpected path while showing formatted unfocused text,
    // reload the raw formula into ImGui's internal edit buffer immediately.
    if (itemActivated && !isSessionOwner) {
        session.active_id = id;
        session.original_formula = cfg.stored_formula;
        session.edited = false;
        isSessionOwner = true;
        if (!useExternal) {
            session.buffer = initialEditText;
            std::snprintf(stackBuf, sizeof(stackBuf), "%s", initialEditText.c_str());
            if (ImGuiInputTextState* st = ImGui::GetInputTextState(id)) {
                st->ReloadUserBufAndSelectAll();
            }
        } else {
            session.buffer = activeBuf;
        }
    }

    if (textChanged) {
        if (session.active_id == id) {
            session.buffer = activeBuf;
            session.edited = true;
        }
    }

    // Draw subtle `fx` badge when unfocused and backed by a valid non-trivial formula.
    if (!itemActive && !cfg.always_edit_mode && !hasStoredError && expr::isMathFormula(cfg.stored_formula)) {
        drawFormulaBadgeOverlay(itemMin, itemMax);
    }

    const EvalCheck postCheck = (itemActive || itemDeactivated || cfg.always_edit_mode || textChanged)
        ? evaluateBuffer(activeBuf, cfg.eval_options, cfg.allow_empty)
        : evaluateBuffer(cfg.stored_formula, cfg.eval_options, cfg.allow_empty);

    res.active = itemActive;
    res.activated = itemActivated;
    res.text_changed = textChanged;
    res.valid = postCheck.valid;
    res.is_empty = postCheck.is_empty;
    res.is_formula = postCheck.is_formula;
    res.value = postCheck.value;
    res.current_text = postCheck.trimmed;
    res.error = postCheck.error;
    res.deactivated = itemDeactivated;
    res.hovered = itemHovered;
    res.tooltip_addition = buildFormulaTooltipSuffix(cfg.stored_formula, cfg.stored_error);

    const bool wasOwner = (session.active_id == id) || cfg.always_edit_mode;
    const bool enterTriggered = enterKey && (itemActive || itemDeactivated || ImGui::IsItemFocused());

    if (itemDeactivated && escKey) {
        res.cancelled = true;
        if (session.active_id == id) {
            session.clearActive();
        }
    } else if (wasOwner && enterTriggered) {
        res.enter_pressed = true;
        if (postCheck.valid) {
            res.committed = true;
            if (itemActive) {
                ImGui::ClearActiveID();
                res.active = false;
            }
            if (session.active_id == id) {
                session.clearActive();
            }
        } else if (itemDeactivated) {
            res.cancelled = true;
            if (session.active_id == id) {
                session.clearActive();
            }
        }
    } else if (itemDeactivated) {
        const bool hadEdits = itemDeactivatedAfterEdit || (session.active_id == id && session.edited);
        if (hadEdits) {
            if (postCheck.valid) {
                res.committed = true;
            } else {
                res.cancelled = true;
            }
        }
        if (session.active_id == id) {
            session.clearActive();
        }
    }

    // Inline live preview or error text beneath the field while editing (or in always_edit_mode popups).
    if (cfg.show_inline_preview && (res.active || cfg.always_edit_mode)) {
        if (!postCheck.valid && !postCheck.trimmed.empty()) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(160.0f, itemMax.x - itemMin.x));
            ImGui::TextColored(formulaErrorTextColor(), "%s", postCheck.error.c_str());
            ImGui::PopTextWrapPos();
        } else if (postCheck.valid && !postCheck.is_empty && postCheck.is_formula) {
            const std::string previewStr = formatPreviewNumber(
                postCheck.value, cfg.eval_options, cfg.display_precision, cfg.preview_unit_suffix);
            ScopedFont mathFontScope(FontRegistry::resolveMathFont());
            ImGui::TextColored(formulaPreviewTextColor(), "= %s", previewStr.c_str());
        }
    }

    return res;
}

MathScalarWidgetResult drawMathScalarWidget(MathEditSession& session, const MathScalarWidgetConfig& cfg) {
    MathScalarWidgetResult res;
    res.value = cfg.current_value;

    const std::string tooltipSuffix = buildFormulaTooltipSuffix(
        cfg.has_stored_formula ? std::string_view(cfg.stored_formula) : std::string_view{},
        cfg.stored_error);
    const std::string fullTooltip = combineTooltips(cfg.base_tooltip, tooltipSuffix);

    auto recordHover = [&]() {
        if (ImGui::IsItemHovered()) {
            res.hovered_tooltip = fullTooltip;
            emitWidgetTooltip(fullTooltip, cfg.in_node_body);
        }
    };

    expr::UserMathOptions mathOpts;
    mathOpts.allow_negative = !cfg.has_min || cfg.min_val < 0.0;
    if (cfg.has_min) mathOpts.min_value = cfg.min_val;
    if (cfg.has_max) mathOpts.max_value = cfg.max_val;
    mathOpts.clamp_to_bounds = true;
    mathOpts.integer_mode = cfg.is_int;

    const std::string fallbackEditText = expr::formatNumberAsFormula(cfg.current_value, cfg.is_int);
    const std::string editFormula = (cfg.has_stored_formula && !cfg.stored_formula.empty())
        ? cfg.stored_formula
        : fallbackEditText;
    const std::string unfocusedDisplay = formatUnfocusedScalar(
        cfg.current_value, cfg.is_int, cfg.display_format, cfg.display_precision);

    std::string deferredPreviewText;
    bool deferredPreviewIsError = false;

    auto runMathTextWidget = [&](float w, bool autoFocus, bool isSwapped, bool deferPreview) {
        res.is_text_mode = true;
        MathInputConfig mcfg;
        mcfg.label = cfg.label;
        mcfg.width = w;
        mcfg.stored_formula = cfg.has_stored_formula ? cfg.stored_formula : std::string{};
        mcfg.edit_formula = editFormula;
        mcfg.display_value_text = unfocusedDisplay;
        mcfg.stored_error = cfg.stored_error;
        mcfg.preview_unit_suffix = cfg.unit_suffix;
        mcfg.eval_options = mathOpts;
        mcfg.display_precision = cfg.display_precision;
        mcfg.allow_empty = false;
        mcfg.auto_focus = autoFocus;
        mcfg.show_inline_preview = !deferPreview;
        mcfg.always_edit_mode = isSwapped;

        MathInputResult mres = drawMathInput(session, mcfg);
        res.active = mres.active;
        res.activated = mres.activated;
        res.deactivated = mres.deactivated;
        res.cancelled = mres.cancelled;

        if (deferPreview && (mres.active || isSwapped)) {
            if (!mres.valid && !mres.current_text.empty()) {
                deferredPreviewText = mres.error;
                deferredPreviewIsError = true;
            } else if (mres.valid && !mres.is_empty && mres.is_formula) {
                deferredPreviewText = "= " + formatPreviewNumber(
                    mres.value, mathOpts, cfg.display_precision, cfg.unit_suffix);
                deferredPreviewIsError = false;
            }
        }

        if (mres.hovered) {
            res.hovered_tooltip = fullTooltip;
            emitWidgetTooltip(fullTooltip, cfg.in_node_body);
        }

        if (mres.text_changed && mres.valid && !mres.is_empty) {
            res.live_changed = true;
            res.value = mres.value;
            res.formula = mres.current_text;
        }
        if (mres.committed && mres.valid && !mres.is_empty) {
            res.committed = true;
            res.value = mres.value;
            res.formula = mres.current_text;
        }
        if (isSwapped && (mres.committed || mres.cancelled || (mres.deactivated && !mres.active))) {
            session.swap_text_id = 0;
            session.swap_focus_next_frame = false;
        }
    };

    const bool hasBounded = cfg.has_min && cfg.has_max && (cfg.min_val < cfg.max_val);

    // Pure `Input` widget always renders via `drawMathInput`.
    if (cfg.widget == gamedata::UiWidget::Input) {
        runMathTextWidget(cfg.width, /*autoFocus=*/false, /*isSwapped=*/false, /*deferPreview=*/false);
        return res;
    }

    // Stepper `-` button (if Stepper)
    float numericWidth = cfg.width;
    const float frameH = ImGui::GetFrameHeight();
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const bool isStepper = (cfg.widget == gamedata::UiWidget::Stepper);

    if (isStepper) {
        const float totalW = (cfg.width > 0.0f) ? cfg.width : ImGui::GetContentRegionAvail().x;
        numericWidth = std::max(36.0f, totalW - (frameH + spacing) * 2.0f);

        const bool atMin = cfg.has_min && (cfg.is_int
            ? (std::llround(cfg.current_value) <= std::llround(cfg.min_val))
            : (cfg.current_value <= cfg.min_val + 1e-12));

        ImGui::BeginDisabled(atMin);
        if (ImGui::Button("-##dec", ImVec2(frameH, frameH))) {
            double next = cfg.current_value - cfg.step;
            if (cfg.is_int) {
                const int64_t mn = cfg.has_min ? std::llround(cfg.min_val) : std::numeric_limits<int64_t>::min();
                const int64_t mx = cfg.has_max ? std::llround(cfg.max_val) : std::numeric_limits<int64_t>::max();
                const int64_t cur64 = std::llround(cfg.current_value);
                const int64_t step64 = std::max<int64_t>(1, std::llround(cfg.step));
                int64_t n64 = (cur64 > mn + step64) ? (cur64 - step64) : mn;
                n64 = std::clamp(n64, mn, mx);
                next = static_cast<double>(n64);
            } else {
                if (cfg.has_min && next < cfg.min_val) next = cfg.min_val;
                if (cfg.has_max && next > cfg.max_val) next = cfg.max_val;
                next = (next == 0.0) ? 0.0 : next;
            }
            res.discrete_commit = true;
            res.committed = true;
            res.value = next;
            res.formula = expr::formatNumberAsFormula(next, cfg.is_int);
            session.swap_text_id = 0;
        }
        ImGui::EndDisabled();
        recordHover();
        ImGui::SameLine();
    }

    // Check whether Drag/Slider/Stepper center widget should swap into inline `drawMathInput`.
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    const ImGuiID id = win ? win->GetID(cfg.label) : 0;

    bool shouldSwapNow = (id != 0 && session.swap_text_id == id);
    bool focusOnSwap = (shouldSwapNow && session.swap_focus_next_frame);
    if (focusOnSwap) {
        session.swap_focus_next_frame = false;
    }

    if (!shouldSwapNow && win && ctx && id != 0) {
        // Keyboard nav / test `PreferInput` activation triggers immediate same-frame swap.
        const bool navPreferInput =
            (ctx->NavActivateId == id) && ((ctx->NavActivateFlags & ImGuiActivateFlags_PreferInput) != 0);
        bool mouseSwap = false;
        if (!navPreferInput && ctx->ActiveId == 0 &&
            ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
            const float calcW = (numericWidth != 0.0f)
                ? ((numericWidth < 0.0f)
                       ? std::max(1.0f, ImGui::GetContentRegionAvail().x + numericWidth)
                       : numericWidth)
                : ImGui::CalcItemWidth();
            const ImVec2 pMin = win->DC.CursorPos;
            const ImVec2 pMax(pMin.x + calcW, pMin.y + frameH);
            if (ImGui::IsMouseHoveringRect(pMin, pMax)) {
                const bool ctrlClick = ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::GetIO().KeyCtrl;
                const bool dblClick = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                if (ctrlClick || dblClick) {
                    mouseSwap = true;
                }
            }
        }
        if (navPreferInput || mouseSwap) {
            session.swap_text_id = id;
            session.swap_focus_next_frame = false;
            shouldSwapNow = true;
            focusOnSwap = mouseSwap; // For navPreferInput, ctx->NavActivateId == id activates InputText directly.
        }
    }

    if (shouldSwapNow) {
        runMathTextWidget(numericWidth, focusOnSwap, /*isSwapped=*/true, /*deferPreview=*/isStepper);
    } else {
        // Normal Drag / Slider scrubbing with ImGuiSliderFlags_NoInput so sscanf never intercepts.
        const ImGuiSliderFlags baseFlags =
            ImGuiSliderFlags_NoInput | ((cfg.has_min && cfg.has_max) ? ImGuiSliderFlags_AlwaysClamp : 0);

        ImGui::SetNextItemWidth(numericWidth);
        bool scrubbed = false;
        double nextVal = cfg.current_value;
        {
            ScopedFont mathFontScope(FontRegistry::resolveMathFont());
            if (cfg.is_int) {
                const int64_t min64 = cfg.has_min ? std::llround(cfg.min_val) : std::numeric_limits<int64_t>::min();
                const int64_t max64 = cfg.has_max ? std::llround(cfg.max_val) : std::numeric_limits<int64_t>::max();
                const int64_t cur64 = std::clamp<int64_t>(std::llround(cfg.current_value), min64, max64);
                constexpr int64_t kI32Min = std::numeric_limits<int32_t>::min();
                constexpr int64_t kI32Max = std::numeric_limits<int32_t>::max();
                const bool useS32 = (cur64 >= kI32Min && cur64 <= kI32Max) &&
                                    (!cfg.has_min || min64 >= kI32Min) &&
                                    (!cfg.has_max || max64 <= kI32Max);
                const char* fmt = cfg.display_format.empty() ? (useS32 ? "%d" : "%lld") : cfg.display_format.c_str();
                if (useS32) {
                    int32_t v = static_cast<int32_t>(cur64);
                    int32_t mn = static_cast<int32_t>(min64);
                    int32_t mx = static_cast<int32_t>(max64);
                    const void* pMin = (cfg.has_min && cfg.has_max) ? &mn : nullptr;
                    const void* pMax = (cfg.has_min && cfg.has_max) ? &mx : nullptr;
                    if (cfg.widget == gamedata::UiWidget::Slider && hasBounded && pMin && pMax) {
                        scrubbed = ImGui::SliderScalar(cfg.label, ImGuiDataType_S32, &v, pMin, pMax, fmt, baseFlags);
                    } else {
                        scrubbed = ImGui::DragScalar(cfg.label, ImGuiDataType_S32, &v, 0.25f, pMin, pMax, fmt, baseFlags);
                    }
                    nextVal = static_cast<double>(std::clamp<int64_t>(static_cast<int64_t>(v), min64, max64));
                } else {
                    int64_t v = cur64;
                    int64_t mn = min64;
                    int64_t mx = max64;
                    const void* pMin = (cfg.has_min && cfg.has_max) ? &mn : nullptr;
                    const void* pMax = (cfg.has_min && cfg.has_max) ? &mx : nullptr;
                    if (cfg.widget == gamedata::UiWidget::Slider && hasBounded && pMin && pMax) {
                        scrubbed = ImGui::SliderScalar(cfg.label, ImGuiDataType_S64, &v, pMin, pMax, fmt, baseFlags);
                    } else {
                        scrubbed = ImGui::DragScalar(cfg.label, ImGuiDataType_S64, &v, 0.25f, pMin, pMax, fmt, baseFlags);
                    }
                    nextVal = static_cast<double>(std::clamp<int64_t>(v, min64, max64));
                }
            } else {
                double v = cfg.current_value;
                const double* pMin = (cfg.has_min && cfg.has_max) ? &cfg.min_val : nullptr;
                const double* pMax = (cfg.has_min && cfg.has_max) ? &cfg.max_val : nullptr;
                const char* fmt = cfg.display_format.empty() ? "%.4g" : cfg.display_format.c_str();
                if (cfg.widget == gamedata::UiWidget::Slider && hasBounded) {
                    scrubbed = ImGui::SliderScalar(
                        cfg.label, ImGuiDataType_Double, &v, &cfg.min_val, &cfg.max_val,
                        fmt, ImGuiSliderFlags_NoInput | ImGuiSliderFlags_AlwaysClamp);
                } else {
                    scrubbed = ImGui::DragScalar(
                        cfg.label, ImGuiDataType_Double, &v, cfg.drag_speed, pMin, pMax, fmt, baseFlags);
                }
                if (scrubbed && std::isfinite(v)) {
                    if (cfg.has_min && v < cfg.min_val) v = cfg.min_val;
                    if (cfg.has_max && v > cfg.max_val) v = cfg.max_val;
                    nextVal = (v == 0.0) ? 0.0 : v;
                } else {
                    scrubbed = false;
                }
            }
        }

        const ImVec2 itemMin = ImGui::GetItemRectMin();
        const ImVec2 itemMax = ImGui::GetItemRectMax();
        const bool itemActive = ImGui::IsItemActive();
        const bool itemActivated = ImGui::IsItemActivated();
        const bool itemDeactivated = ImGui::IsItemDeactivated();
        const bool itemDeactivatedAfterEdit = ImGui::IsItemDeactivatedAfterEdit();

        if (!cfg.stored_error.empty()) {
            drawErrorBorderOverlay(itemMin, itemMax);
        } else if (cfg.has_stored_formula && expr::isMathFormula(cfg.stored_formula)) {
            drawFormulaBadgeOverlay(itemMin, itemMax);
        }

        res.active = itemActive;
        res.activated = itemActivated;
        res.deactivated = itemDeactivated;

        if (scrubbed) {
            res.live_changed = true;
            res.value = nextVal;
            res.formula = expr::formatNumberAsFormula(nextVal, cfg.is_int);
        }
        if (itemDeactivatedAfterEdit) {
            res.committed = true;
            res.value = nextVal;
            res.formula = expr::formatNumberAsFormula(nextVal, cfg.is_int);
        } else if (itemDeactivated &&
                   cfg.widget != gamedata::UiWidget::Slider &&
                   ImGui::IsMouseReleased(ImGuiMouseButton_Left) &&
                   ImGui::IsItemHovered() &&
                   !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left)) {
            // Clean click without drag on Drag/Stepper swaps inline into MathInput.
            session.swap_text_id = id;
            session.swap_focus_next_frame = true;
        }
        recordHover();
    }

    // Stepper `+` button (if Stepper)
    if (isStepper) {
        ImGui::SameLine();
        const bool atMax = cfg.has_max && (cfg.is_int
            ? (std::llround(cfg.current_value) >= std::llround(cfg.max_val))
            : (cfg.current_value >= cfg.max_val - 1e-12));

        ImGui::BeginDisabled(atMax);
        if (ImGui::Button("+##inc", ImVec2(frameH, frameH))) {
            double next = cfg.current_value + cfg.step;
            if (cfg.is_int) {
                const int64_t mn = cfg.has_min ? std::llround(cfg.min_val) : std::numeric_limits<int64_t>::min();
                const int64_t mx = cfg.has_max ? std::llround(cfg.max_val) : std::numeric_limits<int64_t>::max();
                const int64_t cur64 = std::llround(cfg.current_value);
                const int64_t step64 = std::max<int64_t>(1, std::llround(cfg.step));
                int64_t n64 = (cur64 < mx - step64) ? (cur64 + step64) : mx;
                n64 = std::clamp(n64, mn, mx);
                next = static_cast<double>(n64);
            } else {
                if (cfg.has_min && next < cfg.min_val) next = cfg.min_val;
                if (cfg.has_max && next > cfg.max_val) next = cfg.max_val;
                next = (next == 0.0) ? 0.0 : next;
            }
            res.discrete_commit = true;
            res.committed = true;
            res.value = next;
            res.formula = expr::formatNumberAsFormula(next, cfg.is_int);
            session.swap_text_id = 0;
        }
        ImGui::EndDisabled();
        recordHover();
    }

    if (!deferredPreviewText.empty()) {
        if (deferredPreviewIsError) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(160.0f, (cfg.width > 0.0f ? cfg.width : 180.0f)));
            ImGui::TextColored(formulaErrorTextColor(), "%s", deferredPreviewText.c_str());
            ImGui::PopTextWrapPos();
        } else {
            ScopedFont mathFontScope(FontRegistry::resolveMathFont());
            ImGui::TextColored(formulaPreviewTextColor(), "%s", deferredPreviewText.c_str());
        }
    }

    return res;
}
