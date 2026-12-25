#ifndef SETTINGSMANAGER_H
#define SETTINGSMANAGER_H
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "common/FilesystemUtils.h"
#include "core/data/GameDataScanner.h"
#include "core/graph/GraphLayout.h"
#include "core/graph/GridSnap.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/WireGeometry.h"

inline const char* linkStyleToString(LinkStyle style) {
    switch (style) {
        case LinkStyle::Straight:   return "straight";
        case LinkStyle::RightAngle: return "right_angle";
        case LinkStyle::Bezier:
        default:                    return "bezier";
    }
}

inline const char* linkStyleDisplayLabel(LinkStyle style) {
    switch (style) {
        case LinkStyle::Straight:   return "Straight";
        case LinkStyle::RightAngle: return "Right-Angle";
        case LinkStyle::Bezier:
        default:                    return "Bezier";
    }
}

inline const char* linkStyleShortLabel(LinkStyle style) {
    switch (style) {
        case LinkStyle::Straight:   return "Straight";
        case LinkStyle::RightAngle: return "Ortho";
        case LinkStyle::Bezier:
        default:                    return "Bezier";
    }
}

inline LinkStyle linkStyleFromString(std::string_view s) {
    if (s == "straight" || s == "Straight") return LinkStyle::Straight;
    if (s == "right_angle" || s == "right-angle" || s == "Right-Angle" ||
        s == "ortho" || s == "Ortho" || s == "RightAngle") {
        return LinkStyle::RightAngle;
    }
    return LinkStyle::Bezier;
}

inline const char* nodeDensityToString(NodeDensity density) {
    switch (density) {
        case NodeDensity::Minimal:  return "minimal";
        case NodeDensity::Detailed: return "detailed";
        case NodeDensity::Default:
        default:                    return "default";
    }
}

inline const char* nodeDensityDisplayLabel(NodeDensity density) {
    switch (density) {
        case NodeDensity::Minimal:  return "Minimal";
        case NodeDensity::Detailed: return "Detailed";
        case NodeDensity::Default:
        default:                    return "Default";
    }
}

inline const char* nodeDensityShortLabel(NodeDensity density) {
    switch (density) {
        case NodeDensity::Minimal:  return "Min";
        case NodeDensity::Detailed: return "Det";
        case NodeDensity::Default:
        default:                    return "Std";
    }
}

inline NodeDensity nodeDensityFromString(std::string_view s) {
    if (s == "minimal" || s == "Minimal") return NodeDensity::Minimal;
    if (s == "detailed" || s == "Detailed") return NodeDensity::Detailed;
    return NodeDensity::Default;
}

inline const char* snapModifierModeToString(SnapModifierMode mode) {
    switch (mode) {
        case SnapModifierMode::HoldInvert: return "hold_invert";
        case SnapModifierMode::TapToggle:
        default:                           return "tap_toggle";
    }
}

inline const char* snapModifierModeDisplayLabel(SnapModifierMode mode) {
    switch (mode) {
        case SnapModifierMode::HoldInvert: return "Hold to Invert";
        case SnapModifierMode::TapToggle:
        default:                           return "Tap to Toggle";
    }
}

inline SnapModifierMode snapModifierModeFromString(std::string_view s) {
    if (s == "hold_invert" || s == "hold-invert" || s == "HoldInvert" || s == "Hold to Invert") {
        return SnapModifierMode::HoldInvert;
    }
    return SnapModifierMode::TapToggle;
}

struct IconFallbackSettings {
    bool enabled = false;
    std::vector<std::string> order;

    bool operator==(const IconFallbackSettings&) const = default;
};

struct GeneratorBlacklistPreset {
    std::string name;                        // User-chosen preset name (e.g. "EV Standard")
    std::vector<std::string> machine_ids;    // Deduplicated, sorted machine IDs

    bool operator==(const GeneratorBlacklistPreset&) const = default;
};

// Reconciles a saved fallback game-ID priority list against currently scanned packages:
// preserves saved relative priority for installed games, removes deleted/uninstalled games,
// and appends newly scanned game IDs in scan order.
std::vector<std::string> mergeIconFallbackOrder(
    const std::vector<std::string>& savedOrder,
    const std::vector<GameDataPackage>& scannedPackages);

struct AppSettings {
    std::filesystem::path executablePath = getExecutableDirectory().value_or(std::filesystem::current_path());
    bool restorePreviousSession = true;
    std::filesystem::path gameDataPath = executablePath / "game_data";
    std::filesystem::path defaultProjectPath = executablePath / "projects";
    std::string themeName = "Dark";
    std::string fontName = "NotoSans-Regular.ttf"; // must match ImFont debug name
    float fontSize = 18;
    bool showGrid = false;
    bool snapToGrid = false;
    float gridSnapSize = grid_snap::kDefaultGridSnapSize;
    SnapModifierMode snapModifierMode = SnapModifierMode::TapToggle;
    NodeDensity nodeDensity = NodeDensity::Default;
    LinkStyle linkStyle = LinkStyle::Bezier;
    AutoLayoutSpacing autoLayoutSpacing = AutoLayoutSpacing::Standard;
    bool showDebugInfo = false;
    bool autoSaveEnabled = true;
    int autoSaveIntervalMinutes = 5;
    int navigationButtonIndex = 2; // Mouse button index navigate action will react to (0-left, 1-right, 2-middle)
    int maxUndoHistory = 100;
    int maxRecentFiles = 10;

    int windowWidth = 1280;
    int windowHeight = 720;
    bool windowMaximized = false;

    IconFallbackSettings iconFallback;

    // Per-pack saved Production Generator machine blacklist presets, keyed by game.id (e.g. "gtnh")
    std::map<std::string, std::vector<GeneratorBlacklistPreset>> generatorBlacklistPresets;
};

class SettingsManager {
public:
    static SettingsManager& instance();

    void load();
    void save();

    const AppSettings& getSettings() const;

    void setSettings(const AppSettings& settings);

    // Per-pack Production Generator machine blacklist presets (keyed by game.id)
    const std::vector<GeneratorBlacklistPreset>& getGeneratorBlacklistPresets(const std::string& gameId) const;
    bool saveGeneratorBlacklistPreset(const std::string& gameId,
                                      const std::string& presetName,
                                      const std::vector<std::string>& machineIds,
                                      bool persist = true);
    bool deleteGeneratorBlacklistPreset(const std::string& gameId,
                                        const std::string& presetName,
                                        bool persist = true);

    // Session-only override (e.g. from --game_data_dir CLI flag). Applies to
    // getSettings().gameDataPath without overwriting app_settings.json on save.
    void setGameDataPathOverride(std::optional<std::filesystem::path> overridePath);
    bool hasGameDataPathOverride() const { return m_gameDataPathOverride.has_value(); }

private:
    SettingsManager();
    ~SettingsManager() = default;

    SettingsManager(const SettingsManager&) = delete;
    SettingsManager& operator=(const SettingsManager&) = delete;

    void loadAppSettings();
    void saveAppSettings() const;
    AppSettings m_settings;
    std::filesystem::path m_persistedGameDataPath = m_settings.gameDataPath;
    std::optional<std::filesystem::path> m_gameDataPathOverride;

};



#endif //SETTINGSMANAGER_H
