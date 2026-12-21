#include "SessionManager.h"

#include <fstream>
#include <absl/log/log.h>
#include <nlohmann/json.hpp>

#include "common/FilesystemUtils.h"

SessionManager &SessionManager::instance() {
    static SessionManager instance;
    return instance;
}

SessionManager::SessionManager() = default;

void SessionManager::load() {
    std::error_code ec;
    std::filesystem::create_directories(getExecutableDirectory().value_or(std::filesystem::current_path()), ec);
    if (ec) {
        LOG(ERROR) << "Failed to create settings directory: " << ec.message();
    }
    loadSession();
}

void SessionManager::save() {
    saveSession();
}

const SessionState &SessionManager::getSessionState() const {
    return m_state;
}

void SessionManager::setSessionState(const SessionState &state) {
    m_state = state;
}

void SessionManager::loadSession() {
    VLOG(2) << "Loading session from file.";
    const auto path = getExecutableDirectory().value_or(std::filesystem::current_path()) / "session.json";
    if (!std::filesystem::exists(path)) {
        LOG(INFO) << "Session file does not exist, using defaults.";
        return;
    }
    std::ifstream f(path);
    if (!f) {
        LOG(ERROR) << "Failed to open session file: " << path;
        return;
    }

    try {
        nlohmann::json j;
        f >> j;

        if (j.contains("openProjectPaths") && j["openProjectPaths"].is_array()) {
            m_state.openProjectPaths.clear();
            for (const auto &item : j["openProjectPaths"]) {
                if (item.is_string()) {
                    m_state.openProjectPaths.emplace_back(pathFromUtf8(item.get<std::string>()));
                }
            }
        }
        if (j.contains("activeProjectIndex") && j["activeProjectIndex"].is_number_integer()) {
            m_state.activeProjectIndex = j["activeProjectIndex"].get<int>();
        }
        if (j.contains("panels") && j["panels"].is_object()) {
            const auto& panels = j["panels"];
            if (panels.contains("inspector") && panels["inspector"].is_boolean()) {
                m_state.showInspector = panels["inspector"].get<bool>();
            }
            if (panels.contains("totals") && panels["totals"].is_boolean()) {
                m_state.showTotals = panels["totals"].get<bool>();
            }
            if (panels.contains("globals") && panels["globals"].is_boolean()) {
                m_state.showGlobals = panels["globals"].get<bool>();
            }
            if (panels.contains("explorer") && panels["explorer"].is_boolean()) {
                m_state.showExplorer = panels["explorer"].get<bool>();
            }
            if (panels.contains("problems") && panels["problems"].is_boolean()) {
                m_state.showProblems = panels["problems"].get<bool>();
            }
            if (panels.contains("generator") && panels["generator"].is_boolean()) {
                m_state.showGenerator = panels["generator"].get<bool>();
            }
        }
        if (j.contains("packPanels") && j["packPanels"].is_object()) {
            m_state.packPanels.clear();
            for (auto it = j["packPanels"].begin(); it != j["packPanels"].end(); ++it) {
                if (it.value().is_boolean()) {
                    m_state.packPanels[it.key()] = it.value().get<bool>();
                }
            }
        }
    } catch (const std::exception &e) {
        LOG(ERROR) << "Failed to parse session file: " << e.what();
    }
    LOG(INFO) << "Session loaded: " << m_state.openProjectPaths.size()
               << " open projects, active index: " << m_state.activeProjectIndex;
}

void SessionManager::saveSession() const {
    VLOG(2) << "Saving session to file.";
    auto file = getExecutableDirectory().value_or(std::filesystem::current_path()) / "session.json";
    std::filesystem::path tmp = file;
    tmp += ".tmp";
    std::error_code dirEc;
    std::filesystem::create_directories(file.parent_path(), dirEc);
    try {
        nlohmann::json j;
        j["openProjectPaths"] = nlohmann::json::array();
        for (const auto &path : m_state.openProjectPaths) {
            j["openProjectPaths"].push_back(pathToUtf8(path));
        }
        j["activeProjectIndex"] = m_state.activeProjectIndex;
        j["panels"] = {
            {"inspector", m_state.showInspector},
            {"totals", m_state.showTotals},
            {"globals", m_state.showGlobals},
            {"explorer", m_state.showExplorer},
            {"problems", m_state.showProblems},
            {"generator", m_state.showGenerator}
        };
        if (!m_state.packPanels.empty()) {
            nlohmann::json pp = nlohmann::json::object();
            for (const auto& [k, v] : m_state.packPanels) {
                pp[k] = v;
            }
            j["packPanels"] = std::move(pp);
        }
        {
            std::ofstream ofs(tmp);
            if (!ofs) {
                LOG(ERROR) << "Failed to open temporary session file for write: " << tmp;
                return;
            }
            ofs << j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
            ofs.flush();
            if (!ofs.good()) {
                LOG(ERROR) << "Failed to write session data to temporary file: " << tmp;
                ofs.close();
                std::error_code ec;
                std::filesystem::remove(tmp, ec);
                return;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, file, ec);
        if (ec) {
            LOG(ERROR) << "Failed to rename temp session file to final path: " << ec.message();
            std::filesystem::remove(tmp, ec);
            return;
        }
    } catch (const std::exception &e) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        LOG(ERROR) << "Exception while saving session: " << e.what();
        return;
    }
    LOG(INFO) << "Session saved.";
}
