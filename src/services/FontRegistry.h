#ifndef FONTREGISTRY_H
#define FONTREGISTRY_H

#include "imgui.h"

#include <filesystem>
#include <string>
#include <vector>

struct ImGuiContext;

class FontRegistry {
public:
    static FontRegistry& instance();

    void reset();
    void loadFromFontsDirectory(const std::filesystem::path& fontsDir,
                                const std::string& preferredUiFontName);

    // Selects the active UI prose font by ImFont debug name (sets ImGuiIO::FontDefault).
    ImFont* setUiFontByName(const std::string& fontName);

    // Returns the active UI prose font (or ImGui default font if not explicitly registered).
    ImFont* uiFont() const;

    // Returns the bundled tabular monospace Regular font for numbers/rates/counts/metrics,
    // falling back to uiFont() when unavailable.
    ImFont* mathFont() const;

    // Returns the bundled tabular monospace Italic font for active math expressions,
    // falling back to mathFont() when unavailable.
    ImFont* mathItalicFont() const;

    // True when the bundled JetBrains Mono Regular / Italic fonts are loaded in the current context.
    bool hasBundledMathFont() const;
    bool hasBundledMathItalicFont() const;

    // Selectable UI prose fonts (excludes bundled mono/ math fonts).
    const std::vector<ImFont*>& uiFonts() const;

    static ImFont* resolveUiFont() { return instance().uiFont(); }
    static ImFont* resolveMathFont() { return instance().mathFont(); }
    static ImFont* resolveMathItalicFont() { return instance().mathItalicFont(); }

private:
    FontRegistry() = default;
    ~FontRegistry() = default;
    FontRegistry(const FontRegistry&) = delete;
    FontRegistry& operator=(const FontRegistry&) = delete;

    bool isCurrentContextValid() const;

    ImGuiContext* m_context = nullptr;
    ImFontAtlas* m_atlas = nullptr;
    ImFont* m_uiFont = nullptr;
    ImFont* m_mathFont = nullptr;
    ImFont* m_mathItalicFont = nullptr;
    std::vector<ImFont*> m_uiFonts;
};

class ScopedFont {
public:
    explicit ScopedFont(ImFont* font, float fontSizeBase = 0.0f) {
        if (font != nullptr && ImGui::GetCurrentContext() != nullptr) {
            ImGui::PushFont(font, fontSizeBase);
            m_pushed = true;
        }
    }

    ~ScopedFont() {
        if (m_pushed) {
            ImGui::PopFont();
        }
    }

    ScopedFont(const ScopedFont&) = delete;
    ScopedFont& operator=(const ScopedFont&) = delete;

private:
    bool m_pushed = false;
};

#endif // FONTREGISTRY_H
