#include "SettingsManager.h"

#include <fstream>
#include <algorithm>
#include <cctype>
#include <unordered_set>
#include <absl/log/log.h>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace {

std::string trimPresetName(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

std::string toLowerAsciiPreset(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::vector<std::string> normalizePresetMachineIds(const std::vector<std::string>& raw) {
    std::vector<std::string> out;
    out.reserve(raw.size());
    for (const auto& id : raw) {
        if (!id.empty()) {
            out.push_back(id);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

} // namespace

std::vector<std::string> mergeIconFallbackOrder(
    const std::vector<std::string>& savedOrder,
    const std::vector<GameDataPackage>& scannedPackages) {
    std::unordered_set<std::string> installedIds;
    installedIds.reserve(scannedPackages.size());
    for (const auto& pkg : scannedPackages) {
        if (!pkg.uuid.empty()) {
            installedIds.insert(pkg.uuid);
        }
    }

    std::vector<std::string> merged;
    merged.reserve(installedIds.size());
    std::unordered_set<std::string> seen;
    seen.reserve(installedIds.size());

    // Keep installed games in their saved priority order; remove deleted/uninstalled games.
    for (const auto& id : savedOrder) {
        if (id.empty() || !installedIds.contains(id)) {
            continue;
        }
        if (seen.insert(id).second) {
            merged.push_back(id);
        }
    }

    // Append newly scanned installed games in scan order.
    for (const auto& pkg : scannedPackages) {
        if (pkg.uuid.empty()) {
            continue;
        }
        if (seen.insert(pkg.uuid).second) {
            merged.push_back(pkg.uuid);
        }
    }

    return merged;
}

SettingsManager& SettingsManager::instance() {
    static SettingsManager instance;
    return instance;
}

void SettingsManager::load() {
    std::error_code ec;
    std::filesystem::create_directories(getExecutableDirectory().value_or(std::filesystem::current_path()), ec);
    if (ec) {
        LOG(ERROR) << "Failed to create settings directory: " << ec.message();
    }
    loadAppSettings();
}

void SettingsManager::save() {
    saveAppSettings();
}

const AppSettings& SettingsManager::getSettings() const {
    return m_settings;
}

void SettingsManager::setSettings(const AppSettings &settings) {
    m_settings = settings;
    m_settings.gridSnapSize = grid_snap::clampGridSnapSize(m_settings.gridSnapSize);
    m_settings.autoSaveIntervalMinutes = std::clamp(m_settings.autoSaveIntervalMinutes, 1, 60);
    m_settings.windowWidth = std::max(640, m_settings.windowWidth);
    m_settings.windowHeight = std::max(480, m_settings.windowHeight);
    m_settings.maxRecentFiles = std::max(0, m_settings.maxRecentFiles);
    if (m_settings.navigationButtonIndex != 1 && m_settings.navigationButtonIndex != 2) {
        m_settings.navigationButtonIndex = 2;
    }
    if (m_gameDataPathOverride.has_value()) {
        if (m_settings.gameDataPath != *m_gameDataPathOverride) {
            m_gameDataPathOverride.reset();
            m_persistedGameDataPath = m_settings.gameDataPath;
        }
    } else {
        m_persistedGameDataPath = m_settings.gameDataPath;
    }
}

void SettingsManager::setGameDataPathOverride(std::optional<std::filesystem::path> overridePath) {
    if (overridePath.has_value() && !overridePath->empty()) {
        if (!m_gameDataPathOverride.has_value()) {
            m_persistedGameDataPath = m_settings.gameDataPath;
        }
        m_gameDataPathOverride = std::move(*overridePath);
        m_settings.gameDataPath = *m_gameDataPathOverride;
    } else {
        if (m_gameDataPathOverride.has_value()) {
            m_settings.gameDataPath = m_persistedGameDataPath;
            m_gameDataPathOverride.reset();
        }
    }
}

const std::vector<GeneratorBlacklistPreset>& SettingsManager::getGeneratorBlacklistPresets(
    const std::string& gameId) const {
    static const std::vector<GeneratorBlacklistPreset> kEmpty;
    if (gameId.empty()) return kEmpty;
    auto it = m_settings.generatorBlacklistPresets.find(gameId);
    return (it != m_settings.generatorBlacklistPresets.end()) ? it->second : kEmpty;
}

bool SettingsManager::saveGeneratorBlacklistPreset(
    const std::string& gameId,
    const std::string& presetName,
    const std::vector<std::string>& machineIds,
    bool persist) {
    const std::string trimmedName = trimPresetName(presetName);
    if (gameId.empty() || trimmedName.empty()) {
        return false;
    }
    auto normalized = normalizePresetMachineIds(machineIds);
    const std::string targetLower = toLowerAsciiPreset(trimmedName);
    auto& list = m_settings.generatorBlacklistPresets[gameId];
    bool updated = false;
    for (auto& existing : list) {
        if (toLowerAsciiPreset(existing.name) == targetLower) {
            existing.name = trimmedName;
            existing.machine_ids = std::move(normalized);
            updated = true;
            break;
        }
    }
    if (!updated) {
        list.push_back(GeneratorBlacklistPreset{trimmedName, std::move(normalized)});
    }
    if (persist) {
        saveAppSettings();
    }
    return true;
}

bool SettingsManager::deleteGeneratorBlacklistPreset(
    const std::string& gameId,
    const std::string& presetName,
    bool persist) {
    const std::string trimmedName = trimPresetName(presetName);
    if (gameId.empty() || trimmedName.empty()) {
        return false;
    }
    auto mapIt = m_settings.generatorBlacklistPresets.find(gameId);
    if (mapIt == m_settings.generatorBlacklistPresets.end()) {
        return false;
    }
    const std::string targetLower = toLowerAsciiPreset(trimmedName);
    auto& list = mapIt->second;
    const auto oldSize = list.size();
    list.erase(
        std::remove_if(list.begin(), list.end(), [&](const GeneratorBlacklistPreset& p) {
            return toLowerAsciiPreset(p.name) == targetLower;
        }),
        list.end());
    if (list.size() == oldSize) {
        return false;
    }
    if (list.empty()) {
        m_settings.generatorBlacklistPresets.erase(mapIt);
    }
    if (persist) {
        saveAppSettings();
    }
    return true;
}

SettingsManager::SettingsManager() = default;

void SettingsManager::loadAppSettings() {
    VLOG(2) << "Loading app settings from file.";
    const auto path = getExecutableDirectory().value_or(std::filesystem::current_path()) / "app_settings.json";
    if (!std::filesystem::exists(path)) {
        LOG(WARNING) << "Settings file does not exist, using defaults.";
        return;
    }

    std::ifstream f(path);
    if (!f) {
        LOG(ERROR) << "Failed to open settings file: " << path;
        return;
    }
    std::filesystem::path executablePath = getExecutableDirectory().value_or(std::filesystem::current_path());
    try {
        json j;
        f >> j;

        if (j.contains("gameDataPath") && j["gameDataPath"].is_string()) {
            m_settings.gameDataPath = pathFromUtf8(j["gameDataPath"].get<std::string>());
        }
        if (j.contains("defaultProjectPath") && j["defaultProjectPath"].is_string()) {
            m_settings.defaultProjectPath = pathFromUtf8(j["defaultProjectPath"].get<std::string>());
        }
        if (j.contains("restorePreviousSession") && j["restorePreviousSession"].is_boolean()) {
            m_settings.restorePreviousSession = j["restorePreviousSession"].get<bool>();
        }
        if (j.contains("themeName") && j["themeName"].is_string()) {
            m_settings.themeName = j["themeName"].get<std::string>();
        }
        if (j.contains("fontName") && j["fontName"].is_string()) {
            m_settings.fontName = j["fontName"].get<std::string>();
        }
        if (j.contains("fontSize") && j["fontSize"].is_number()) {
            float fs = j["fontSize"].get<float>();
            if (fs > 0.0f) {
                m_settings.fontSize = fs;
            }
        }
        if (j.contains("showGrid") && j["showGrid"].is_boolean()) {
            m_settings.showGrid = j["showGrid"].get<bool>();
        }
        if (j.contains("snapToGrid") && j["snapToGrid"].is_boolean()) {
            m_settings.snapToGrid = j["snapToGrid"].get<bool>();
        }
        if (j.contains("gridSnapSize") && j["gridSnapSize"].is_number()) {
            m_settings.gridSnapSize = grid_snap::clampGridSnapSize(j["gridSnapSize"].get<float>());
        }
        if (j.contains("snapModifierMode") && j["snapModifierMode"].is_string()) {
            m_settings.snapModifierMode = snapModifierModeFromString(j["snapModifierMode"].get<std::string>());
        }
        if (j.contains("nodeDensity") && j["nodeDensity"].is_string()) {
            m_settings.nodeDensity = nodeDensityFromString(j["nodeDensity"].get<std::string>());
        }
        if (j.contains("linkStyle") && j["linkStyle"].is_string()) {
            m_settings.linkStyle = linkStyleFromString(j["linkStyle"].get<std::string>());
        }
        if (j.contains("autoLayoutSpacing") && j["autoLayoutSpacing"].is_string()) {
            m_settings.autoLayoutSpacing = autoLayoutSpacingFromString(j["autoLayoutSpacing"].get<std::string>());
        }
        if (j.contains("showDebug") && j["showDebug"].is_boolean()) {
            m_settings.showDebugInfo = j["showDebug"].get<bool>();
        }
        if (j.contains("autoSaveEnabled") && j["autoSaveEnabled"].is_boolean()) {
            m_settings.autoSaveEnabled = j["autoSaveEnabled"].get<bool>();
        }
        if (j.contains("autoSaveIntervalMinutes") && j["autoSaveIntervalMinutes"].is_number_integer()) {
            m_settings.autoSaveIntervalMinutes = std::clamp(j["autoSaveIntervalMinutes"].get<int>(), 1, 60);
        }
        if (j.contains("navigationButtonIndex") && j["navigationButtonIndex"].is_number_integer()) {
            int btn = j["navigationButtonIndex"].get<int>();
            if (btn == 1 || btn == 2) {
                m_settings.navigationButtonIndex = btn;
            } else {
                m_settings.navigationButtonIndex = 2;
            }
        }
        if (j.contains("maxUndoHistory") && j["maxUndoHistory"].is_number_integer()) {
            m_settings.maxUndoHistory = j["maxUndoHistory"].get<int>();
        }
        if (j.contains("maxRecentFiles") && j["maxRecentFiles"].is_number_integer()) {
            m_settings.maxRecentFiles = std::max(0, j["maxRecentFiles"].get<int>());
        }
        if (j.contains("windowWidth") && j["windowWidth"].is_number_integer()) {
            m_settings.windowWidth = std::max(640, j["windowWidth"].get<int>());
        }
        if (j.contains("windowHeight") && j["windowHeight"].is_number_integer()) {
            m_settings.windowHeight = std::max(480, j["windowHeight"].get<int>());
        }
        if (j.contains("windowMaximized") && j["windowMaximized"].is_boolean()) {
            m_settings.windowMaximized = j["windowMaximized"].get<bool>();
        }
        if (j.contains("icon_fallback") && j["icon_fallback"].is_object()) {
            const auto& fb = j["icon_fallback"];
            if (fb.contains("enabled") && fb["enabled"].is_boolean()) {
                m_settings.iconFallback.enabled = fb["enabled"].get<bool>();
            }
            if (fb.contains("order") && fb["order"].is_array()) {
                m_settings.iconFallback.order.clear();
                std::unordered_set<std::string> seen;
                for (const auto& item : fb["order"]) {
                    if (!item.is_string()) continue;
                    std::string gid = item.get<std::string>();
                    if (gid.empty()) continue;
                    if (seen.insert(gid).second) {
                        m_settings.iconFallback.order.push_back(std::move(gid));
                    }
                }
            }
        }
        if (j.contains("generator_blacklist_presets") && j["generator_blacklist_presets"].is_object()) {
            m_settings.generatorBlacklistPresets.clear();
            for (const auto& [gameId, arr] : j["generator_blacklist_presets"].items()) {
                if (gameId.empty() || !arr.is_array()) continue;
                std::vector<GeneratorBlacklistPreset> loaded;
                std::unordered_set<std::string> seenNames;
                for (const auto& entry : arr) {
                    if (!entry.is_object()) continue;
                    if (!entry.contains("name") || !entry["name"].is_string()) continue;
                    std::string pname = trimPresetName(entry["name"].get<std::string>());
                    if (pname.empty()) continue;
                    const std::string lowerName = toLowerAsciiPreset(pname);
                    if (!seenNames.insert(lowerName).second) continue;

                    std::vector<std::string> mids;
                    if (entry.contains("machines") && entry["machines"].is_array()) {
                        for (const auto& m : entry["machines"]) {
                            if (m.is_string()) {
                                mids.push_back(m.get<std::string>());
                            }
                        }
                    }
                    loaded.push_back(GeneratorBlacklistPreset{
                        std::move(pname),
                        normalizePresetMachineIds(mids)
                    });
                }
                if (!loaded.empty()) {
                    m_settings.generatorBlacklistPresets.emplace(gameId, std::move(loaded));
                }
            }
        }

    } catch (const std::exception& e) {
        LOG(ERROR) << "Failed to parse settings file: " << e.what();
    }
    m_persistedGameDataPath = m_settings.gameDataPath;
    if (m_gameDataPathOverride.has_value()) {
        m_settings.gameDataPath = *m_gameDataPathOverride;
    }
    LOG(INFO) << "App settings loaded successfully.";
}

void SettingsManager::saveAppSettings() const {
    VLOG(2) << "Saving app settings to file.";
    json j;
    const auto& pathToSave = m_gameDataPathOverride.has_value()
        ? m_persistedGameDataPath
        : m_settings.gameDataPath;
    j["gameDataPath"] = pathToUtf8(pathToSave);
    j["defaultProjectPath"] = pathToUtf8(m_settings.defaultProjectPath);
    j["restorePreviousSession"] = m_settings.restorePreviousSession;
    j["themeName"] = m_settings.themeName;
    j["fontName"] = m_settings.fontName;
    j["fontSize"] = m_settings.fontSize;
    j["showGrid"] = m_settings.showGrid;
    j["snapToGrid"] = m_settings.snapToGrid;
    j["gridSnapSize"] = grid_snap::clampGridSnapSize(m_settings.gridSnapSize);
    j["snapModifierMode"] = snapModifierModeToString(m_settings.snapModifierMode);
    j["nodeDensity"] = nodeDensityToString(m_settings.nodeDensity);
    j["linkStyle"] = linkStyleToString(m_settings.linkStyle);
    j["autoLayoutSpacing"] = autoLayoutSpacingToString(m_settings.autoLayoutSpacing);
    j["showDebug"] = m_settings.showDebugInfo;
    j["autoSaveEnabled"] = m_settings.autoSaveEnabled;
    j["autoSaveIntervalMinutes"] = m_settings.autoSaveIntervalMinutes;
    j["navigationButtonIndex"] = m_settings.navigationButtonIndex;
    j["maxUndoHistory"] = m_settings.maxUndoHistory;
    j["maxRecentFiles"] = m_settings.maxRecentFiles;
    j["windowWidth"] = m_settings.windowWidth;
    j["windowHeight"] = m_settings.windowHeight;
    j["windowMaximized"] = m_settings.windowMaximized;
    j["icon_fallback"] = {
        {"enabled", m_settings.iconFallback.enabled},
        {"order", m_settings.iconFallback.order}
    };
    json presetsObj = json::object();
    for (const auto& [gameId, presets] : m_settings.generatorBlacklistPresets) {
        if (gameId.empty() || presets.empty()) continue;
        json arr = json::array();
        for (const auto& p : presets) {
            if (p.name.empty()) continue;
            arr.push_back({
                {"name", p.name},
                {"machines", p.machine_ids}
            });
        }
        if (!arr.empty()) {
            presetsObj[gameId] = std::move(arr);
        }
    }
    j["generator_blacklist_presets"] = std::move(presetsObj);
    const auto path = getExecutableDirectory().value_or(std::filesystem::current_path()) / "app_settings.json";
    std::filesystem::path tmp = path;
    tmp += ".tmp";
    std::error_code dirEc;
    std::filesystem::create_directories(path.parent_path(), dirEc);
    try {
        {
            std::ofstream o(tmp);
            if (!o.is_open()) {
                LOG(ERROR) << "Failed to open temporary settings file for writing: " << tmp;
                return;
            }
            o << j.dump(4, ' ', false, json::error_handler_t::replace);
            o.flush();
            if (!o.good()) {
                LOG(ERROR) << "Failed to write app settings to temporary file: " << tmp;
                o.close();
                std::error_code ec;
                std::filesystem::remove(tmp, ec);
                return;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            LOG(ERROR) << "Failed to rename temp settings file to final path: " << ec.message();
            std::filesystem::remove(tmp, ec);
            return;
        }
        LOG(INFO) << "App settings saved successfully.";
    } catch (const std::exception& e) {
        LOG(ERROR) << "Exception while saving app settings: " << e.what();
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
    }
}
