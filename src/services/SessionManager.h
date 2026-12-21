#ifndef SESSIONMANAGER_H
#define SESSIONMANAGER_H
#include <vector>
#include <filesystem>
#include <string>
#include <unordered_map>

struct SessionState {
    std::vector<std::filesystem::path> openProjectPaths;
    int activeProjectIndex = -1; // -1 means no active project
    bool showInspector = true;
    bool showTotals = true;
    bool showGlobals = true;
    bool showExplorer = false;
    bool showProblems = false;
    bool showGenerator = false;
    std::unordered_map<std::string, bool> packPanels; // "<game_id>:<panel_id>" -> open
};

class SessionManager {
public :
    static SessionManager& instance();

    void load();
    void save();

    const SessionState& getSessionState() const;
    void setSessionState(const SessionState& state);
private:
    SessionManager();
    ~SessionManager() = default;

    SessionManager(const SessionManager&) = delete;
    SessionManager& operator=(const SessionManager&) = delete;

    void loadSession();
    void saveSession() const;

    SessionState m_state;
};



#endif //SESSIONMANAGER_H
