#ifndef NOTIFICATIONMANAGER_H
#define NOTIFICATIONMANAGER_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include <imgui.h>

enum class NotificationType {
    Info,
    Success,
    Warning,
    Error,
    Progress
};

struct NotificationAction {
    std::string label;
    std::function<void()> onClick; // Always executed on the UI thread
    bool dismissOnClick = true;
    bool primary = false;
};

struct NotificationSpec {
    std::string title;
    std::string message;
    NotificationType type = NotificationType::Info;
    float durationSeconds = 5.0f;  // <= 0.0f => persistent toast until updated/dismissed
    std::string tag;               // Optional dedup/update key (replaces active entry with same tag)
    std::string source;            // Optional subtle origin label (e.g. "Project Loader")
    bool showToast = true;         // False => record in Notification Center history silently
    bool recordInHistory = true;   // False => ephemeral toast only (e.g. transient "Project Saved")
    float progress = -1.0f;        // For Progress: < 0 indeterminate, [0..1] determinate
    std::vector<NotificationAction> actions;
};

struct Notification {
    uint64_t id = 0;
    std::string tag;
    std::string source;
    std::string title;
    std::string message;
    NotificationType type = NotificationType::Info;

    std::chrono::steady_clock::time_point createdAt;
    std::chrono::steady_clock::time_point updatedAt;
    std::chrono::steady_clock::time_point toastStartTime;
    float durationMs = 5000.0f;
    float elapsedActiveMs = 0.0f;  // Advances only while not hovered and not persistent
    float alpha = 0.0f;

    // Progress fields (valid when type == NotificationType::Progress)
    float progress = -1.0f;        // < 0 => indeterminate, [0..1] => determinate

    std::vector<NotificationAction> actions;

    bool visibleAsToast = true;
    bool recordInHistory = true;
    bool read = false;
    bool hovered = false;
    bool dismiss = false;
};

struct NotificationSummary {
    size_t activeToastCount = 0;
    size_t activeProgressCount = 0;
    size_t unreadCount = 0;
    size_t historyCount = 0;
    bool hasUnreadError = false;
    bool hasUnreadWarning = false;
    std::string primaryProgressText; // Most recent active progress title/message
    float primaryProgressFraction = -1.0f;
};

class NotificationManager {
public:
    static constexpr size_t kMaxVisibleToasts = 4;
    static constexpr size_t kMaxHistoryEntries = 50;
    static constexpr float kFadeInMs = 150.0f;
    static constexpr float kFadeOutMs = 250.0f;
    static constexpr float kMinUnhoverRemainingMs = 1500.0f;

    static NotificationManager& instance();

    static float defaultDurationSeconds(NotificationType type);
    static std::string formatRelativeTime(std::chrono::steady_clock::duration elapsed);

    // Backward-compatible entry points (use type-appropriate default duration when omitted)
    uint64_t addNotification(const std::string& title, const std::string& message,
                             NotificationType type = NotificationType::Info);
    uint64_t addNotification(const std::string& title, const std::string& message,
                             NotificationType type, float durationSeconds);

    // Transient toast-only entry points (shown as floating toast, never saved in Notification Center history)
    uint64_t addToast(const std::string& title, const std::string& message,
                      NotificationType type = NotificationType::Info);
    uint64_t addToast(const std::string& title, const std::string& message,
                      NotificationType type, float durationSeconds);

    // Rich notification API (all thread-safe)
    uint64_t notify(NotificationSpec spec);
    uint64_t beginProgress(const std::string& title, const std::string& message,
                           const std::string& tag = {},
                           std::function<void()> onCancel = {});
    bool updateProgress(uint64_t id, float progress, const std::string& message = {});
    // Completes a progress notification.
    // lingerSeconds > 0: shows completion toast for lingerSeconds;
    // lingerSeconds == 0: hides toast immediately (keeps in history if recordInHistory);
    // lingerSeconds < 0: keeps completion toast persistent until dismissed.
    bool completeProgress(uint64_t id,
                          const std::string& title,
                          const std::string& message,
                          NotificationType finalType = NotificationType::Success,
                          float lingerSeconds = 3.5f,
                          bool recordInHistory = true);

    void dismissToast(uint64_t id);     // Hides toast, keeps entry in history if recordInHistory
    void dismiss(uint64_t id);          // Removes from both toasts and history
    void markAllRead();
    void clearHistory();                // Clears non-Progress history entries
    void clearNotifications();          // Full reset (used by tests)

    void setWakeupCallback(std::function<void()> cb);
    void triggerWakeup() const;

    NotificationSummary getSummary() const;
    bool hasActiveNotifications() const; // True if any visible toast or active progress task exists
    std::vector<Notification> getNotificationsSnapshot() const;
    // Backward-compatible alias returning a thread-safe snapshot by value.
    std::vector<Notification> getNotifications() const { return getNotificationsSnapshot(); }

    // Deterministic timer/interaction helpers (used by draw() and unit tests)
    void advanceTimers(float deltaMs, bool suppressToasts = false);
    bool setHovered(uint64_t id, bool hovered);
    bool triggerAction(uint64_t id, size_t actionIndex);

    // UI-thread rendering
    void draw(float bottomOffset = 0.0f, float dpiScale = 1.0f, bool suppressToasts = false);
    void drawCenterPopover(bool& isOpen, float bottomOffset = 0.0f, float dpiScale = 1.0f,
                           bool openedThisFrame = false,
                           ImVec2 excludeClickMin = ImVec2(0.0f, 0.0f),
                           ImVec2 excludeClickMax = ImVec2(0.0f, 0.0f));

private:
    NotificationManager() = default;
    ~NotificationManager() = default;

    NotificationManager(const NotificationManager&) = delete;
    NotificationManager& operator=(const NotificationManager&) = delete;

    void advanceTimersLocked(float deltaMs, bool suppressToasts);
    void dismissToastLocked(uint64_t id);
    void pruneDismissedLocked();
    void enforceHistoryLimitLocked();
    std::function<void()> copyWakeupLocked() const;

    mutable std::mutex m_mutex;
    std::vector<Notification> m_notifications; // Oldest-first (newest at back)
    uint64_t m_nextId = 1;
    std::function<void()> m_wakeupCallback;
};

#endif // NOTIFICATIONMANAGER_H
