#include "services/FontRegistry.h"

#include "common/FilesystemUtils.h"

#include <algorithm>
#include <cctype>
#include <system_error>
#include <absl/log/log.h>

namespace {

std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool isInMonoSubdirectory(const std::filesystem::path& fontsDir,
                          const std::filesystem::path& filePath) {
    std::error_code ec;
    const std::filesystem::path rel = std::filesystem::relative(filePath, fontsDir, ec);
    if (ec || rel.empty()) {
        return false;
    }
    auto it = rel.begin();
    if (it == rel.end()) {
        return false;
    }
    return toLowerAscii(it->string()) == "mono";
}

} // namespace

FontRegistry& FontRegistry::instance() {
    static FontRegistry registry;
    return registry;
}

void FontRegistry::reset() {
    m_context = nullptr;
    m_atlas = nullptr;
    m_uiFont = nullptr;
    m_mathFont = nullptr;
    m_mathItalicFont = nullptr;
    m_uiFonts.clear();
}

bool FontRegistry::isCurrentContextValid() const {
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (ctx == nullptr || ctx != m_context) {
        return false;
    }
    return ImGui::GetIO().Fonts == m_atlas;
}

void FontRegistry::loadFromFontsDirectory(const std::filesystem::path& fontsDir,
                                          const std::string& preferredUiFontName) {
    reset();
    if (ImGui::GetCurrentContext() == nullptr) {
        return;
    }

    ImGuiIO& io = ImGui::GetIO();
    m_context = ImGui::GetCurrentContext();
    m_atlas = io.Fonts;

    std::vector<std::filesystem::path> uiFontFiles;
    std::filesystem::path monoRegularPath;
    std::filesystem::path monoItalicPath;

    try {
        std::error_code ec;
        if (!std::filesystem::exists(fontsDir, ec) || ec) {
            LOG(WARNING) << "Fonts folder does not exist: " << pathToUtf8(fontsDir);
            return;
        }
        for (const auto& entry : std::filesystem::recursive_directory_iterator(fontsDir)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            const std::string ext = toLowerAscii(entry.path().extension().string());
            if (ext != ".ttf" && ext != ".otf") {
                continue;
            }
            if (isInMonoSubdirectory(fontsDir, entry.path())) {
                const std::string fname = toLowerAscii(entry.path().filename().string());
                if (fname == "jetbrainsmono-regular.ttf") {
                    monoRegularPath = entry.path();
                } else if (fname == "jetbrainsmono-italic.ttf") {
                    monoItalicPath = entry.path();
                }
            } else {
                uiFontFiles.push_back(entry.path());
            }
        }
        VLOG(2) << "Found " << uiFontFiles.size() << " UI font files in " << pathToUtf8(fontsDir);
    } catch (const std::exception& e) {
        LOG(ERROR) << "Error scanning fonts folder: " << e.what();
        return;
    }

    std::sort(uiFontFiles.begin(), uiFontFiles.end(),
              [](const std::filesystem::path& a, const std::filesystem::path& b) {
                  return pathToUtf8(a) < pathToUtf8(b);
              });

    for (const auto& fp : uiFontFiles) {
        const std::string utf8Path = pathToUtf8(fp);
        ImFont* font = io.Fonts->AddFontFromFileTTF(utf8Path.c_str());
        if (!font) {
            LOG(ERROR) << "Failed to load UI font: " << utf8Path;
        } else {
            m_uiFonts.push_back(font);
            VLOG(2) << "Loaded UI font: " << utf8Path << " as " << font->GetDebugName();
        }
    }

    if (!monoRegularPath.empty()) {
        const std::string utf8Path = pathToUtf8(monoRegularPath);
        m_mathFont = io.Fonts->AddFontFromFileTTF(utf8Path.c_str());
        if (!m_mathFont) {
            LOG(ERROR) << "Failed to load math Regular font: " << utf8Path;
        } else {
            VLOG(2) << "Loaded math Regular font: " << utf8Path << " as " << m_mathFont->GetDebugName();
        }
    } else {
        LOG(WARNING) << "Bundled math font mono/JetBrainsMono-Regular.ttf not found in " << pathToUtf8(fontsDir);
    }

    if (!monoItalicPath.empty()) {
        const std::string utf8Path = pathToUtf8(monoItalicPath);
        m_mathItalicFont = io.Fonts->AddFontFromFileTTF(utf8Path.c_str());
        if (!m_mathItalicFont) {
            LOG(ERROR) << "Failed to load math Italic font: " << utf8Path;
        } else {
            VLOG(2) << "Loaded math Italic font: " << utf8Path << " as " << m_mathItalicFont->GetDebugName();
        }
    } else {
        LOG(WARNING) << "Bundled math italic font mono/JetBrainsMono-Italic.ttf not found in " << pathToUtf8(fontsDir);
    }

    if (m_uiFonts.empty()) {
        LOG(WARNING) << "No UI font files found, using default ImGui font.";
    }

    if (setUiFontByName(preferredUiFontName) == nullptr && !preferredUiFontName.empty()) {
        LOG(WARNING) << "Could not find font '" << preferredUiFontName
                     << "' from settings. Using ImGui default font.";
    }
}

ImFont* FontRegistry::setUiFontByName(const std::string& fontName) {
    if (ImGui::GetCurrentContext() == nullptr) {
        return nullptr;
    }

    ImFont* found = nullptr;
    if (isCurrentContextValid() && !m_uiFonts.empty()) {
        for (ImFont* f : m_uiFonts) {
            if (f && f->GetDebugName() == fontName) {
                found = f;
                break;
            }
        }
    } else {
        for (ImFont* f : ImGui::GetIO().Fonts->Fonts) {
            if (f && f->GetDebugName() == fontName) {
                found = f;
                break;
            }
        }
    }

    if (found) {
        ImGui::GetIO().FontDefault = found;
        if (isCurrentContextValid()) {
            m_uiFont = found;
        }
        VLOG(2) << "Set default font to " << fontName;
    }
    return found;
}

ImFont* FontRegistry::uiFont() const {
    if (ImGui::GetCurrentContext() == nullptr) {
        return nullptr;
    }
    if (isCurrentContextValid() && m_uiFont != nullptr) {
        return m_uiFont;
    }
    return ImGui::GetIO().FontDefault;
}

ImFont* FontRegistry::mathFont() const {
    if (isCurrentContextValid() && m_mathFont != nullptr) {
        return m_mathFont;
    }
    return uiFont();
}

ImFont* FontRegistry::mathItalicFont() const {
    if (isCurrentContextValid() && m_mathItalicFont != nullptr) {
        return m_mathItalicFont;
    }
    return mathFont();
}

bool FontRegistry::hasBundledMathFont() const {
    return isCurrentContextValid() && m_mathFont != nullptr;
}

bool FontRegistry::hasBundledMathItalicFont() const {
    return isCurrentContextValid() && m_mathItalicFont != nullptr;
}

const std::vector<ImFont*>& FontRegistry::uiFonts() const {
    static const std::vector<ImFont*> kEmpty;
    if (!isCurrentContextValid()) {
        return kEmpty;
    }
    return m_uiFonts;
}
