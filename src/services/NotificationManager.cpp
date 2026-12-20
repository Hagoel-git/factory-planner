#include "NotificationManager.h"

#include "editor/Theme.h"
#include "editor/widgets/VectorIcons.h"

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>

namespace {

ImVec4 getNotificationColor(NotificationType type, const theme::ThemePalette& palette) {
    switch (type) {
        case NotificationType::Success:  return palette.statusOk;
        case NotificationType::Warning:  return palette.statusWarning;
        case NotificationType::Error:    return palette.statusError;
        case NotificationType::Progress: return palette.accent;
        case NotificationType::Info:
        default:                         return palette.statusInfo;
    }
}

void drawNotificationIcon(ImDrawList* dl, ImVec2 center, float size, NotificationType type,
                          ImU32 color, double timeSeconds) {
    if (!dl || size <= 0.0f) return;
    switch (type) {
        case NotificationType::Success:
            ui_icons::drawCheckmark(dl, center, size, color, std::max(1.5f, size * 0.13f));
            break;
        case NotificationType::Warning:
            ui_icons::drawWarningTriangle(dl, center, size, color, std::max(1.3f, size * 0.11f));
            break;
        case NotificationType::Error:
            ui_icons::drawErrorCircle(dl, center, size, color);
            break;
        case NotificationType::Progress: {
            const float angle = static_cast<float>(std::fmod(timeSeconds * 4.5, 6.283185307179586));
            ui_icons::drawSpinner(dl, center, size * 0.42f, color, angle, std::max(1.5f, size * 0.13f));
            break;
        }
        case NotificationType::Info:
        default:
            ui_icons::drawInfoCircle(dl, center, size, color);
            break;
    }
}

void drawSlimProgressBar(ImDrawList* dl, ImVec2 minPos, float width, float height, float progress,
                         double timeSeconds, const theme::ThemePalette& palette) {
    if (!dl || width <= 1.0f || height <= 0.0f) return;
    const float rounding = height * 0.5f;
    const ImVec2 maxPos(minPos.x + width, minPos.y + height);
    dl->AddRectFilled(minPos, maxPos, ImGui::GetColorU32(palette.frameBg), rounding);

    const ImU32 accentCol = ImGui::GetColorU32(palette.accent);
    if (progress >= 0.0f) {
        const float clamped = std::clamp(progress, 0.0f, 1.0f);
        if (clamped > 0.0f) {
            const float fillW = std::max(height, width * clamped);
            dl->AddRectFilled(minPos, ImVec2(minPos.x + std::min(width, fillW), maxPos.y), accentCol, rounding);
        }
    } else {
        // Indeterminate smooth sliding bar
        const float segW = std::max(height * 2.0f, width * 0.30f);
        const float cycle = static_cast<float>(std::fmod(timeSeconds * 0.85, 1.0));
        const float startX = minPos.x - segW + cycle * (width + segW);
        dl->PushClipRect(minPos, maxPos, true);
        dl->AddRectFilled(ImVec2(startX, minPos.y), ImVec2(startX + segW, maxPos.y), accentCol, rounding);
        dl->PopClipRect();
    }
}

bool isPersistentNotification(const Notification& n) {
    return n.type == NotificationType::Progress || n.durationMs <= 0.0f;
}

float computeActionRowWidth(const std::vector<NotificationAction>& actions, float dpiScale) {
    if (actions.empty()) return 0.0f;
    const float padX = std::round(8.0f * dpiScale);
    const float spacing = std::round(6.0f * dpiScale);
    float total = 0.0f;
    for (size_t i = 0; i < actions.size(); ++i) {
        const ImVec2 txtSz = ImGui::CalcTextSize(actions[i].label.c_str());
        total += txtSz.x + padX * 2.0f;
        if (i + 1 < actions.size()) {
            total += spacing;
        }
    }
    return total;
}

} // namespace

NotificationManager& NotificationManager::instance() {
    static NotificationManager instance;
    return instance;
}

float NotificationManager::defaultDurationSeconds(NotificationType type) {
    switch (type) {
        case NotificationType::Success:  return 4.5f;
        case NotificationType::Warning:  return 7.0f;
        case NotificationType::Error:    return 8.0f;
        case NotificationType::Progress: return 0.0f;
        case NotificationType::Info:
        default:                         return 5.0f;
    }
}

std::string NotificationManager::formatRelativeTime(std::chrono::steady_clock::duration elapsed) {
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(elapsed).count();
    if (secs < 45) {
        return "just now";
    }
    const auto mins = secs / 60;
    if (mins < 1) {
        return "1m ago";
    }
    if (mins < 60) {
        return std::to_string(mins) + "m ago";
    }
    const auto hours = mins / 60;
    if (hours < 24) {
        return std::to_string(hours) + "h ago";
    }
    const auto days = hours / 24;
    return std::to_string(days) + "d ago";
}

uint64_t NotificationManager::addNotification(const std::string& title, const std::string& message,
                                              NotificationType type) {
    return addNotification(title, message, type, defaultDurationSeconds(type));
}

uint64_t NotificationManager::addNotification(const std::string& title, const std::string& message,
                                              NotificationType type, float durationSeconds) {
    NotificationSpec spec;
    spec.title = title;
    spec.message = message;
    spec.type = type;
    spec.durationSeconds = durationSeconds;
    spec.showToast = true;
    spec.recordInHistory = true;
    return notify(std::move(spec));
}

uint64_t NotificationManager::addToast(const std::string& title, const std::string& message,
                                       NotificationType type) {
    return addToast(title, message, type, defaultDurationSeconds(type));
}

uint64_t NotificationManager::addToast(const std::string& title, const std::string& message,
                                       NotificationType type, float durationSeconds) {
    NotificationSpec spec;
    spec.title = title;
    spec.message = message;
    spec.type = type;
    spec.durationSeconds = durationSeconds;
    spec.showToast = true;
    spec.recordInHistory = false;
    return notify(std::move(spec));
}

uint64_t NotificationManager::notify(NotificationSpec spec) {
    std::function<void()> wakeupCb;
    uint64_t id = 0;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto now = std::chrono::steady_clock::now();

        const float durationMs =
            (spec.type == NotificationType::Progress || spec.durationSeconds <= 0.0f)
                ? 0.0f
                : (spec.durationSeconds * 1000.0f);
        const float progress =
            (spec.progress >= 0.0f) ? std::clamp(spec.progress, 0.0f, 1.0f) : -1.0f;

        auto existingIt = m_notifications.end();
        if (!spec.tag.empty()) {
            existingIt = std::find_if(m_notifications.begin(), m_notifications.end(),
                                      [&](const Notification& n) {
                                          return !n.dismiss && n.tag == spec.tag;
                                      });
        }

        if (!spec.showToast && !spec.recordInHistory && spec.type != NotificationType::Progress) {
            if (existingIt != m_notifications.end()) {
                m_notifications.erase(existingIt);
                wakeupCb = copyWakeupLocked();
            }
            return 0;
        }

        if (existingIt != m_notifications.end()) {
            Notification& n = *existingIt;
            n.title = std::move(spec.title);
            n.message = std::move(spec.message);
            n.source = std::move(spec.source);
            n.type = spec.type;
            n.updatedAt = now;
            n.toastStartTime = now;
            n.durationMs = durationMs;
            n.elapsedActiveMs = 0.0f;
            if (!n.visibleAsToast && spec.showToast) {
                n.alpha = 0.0f;
            }
            n.progress = progress;
            n.actions = std::move(spec.actions);
            n.visibleAsToast = spec.showToast;
            n.recordInHistory = spec.recordInHistory;
            n.read = false;
            n.hovered = false;
            n.dismiss = false;

            // Move updated entry to the back (top of history)
            std::rotate(existingIt, existingIt + 1, m_notifications.end());
            id = m_notifications.back().id;
        } else {
            Notification n;
            n.id = m_nextId++;
            n.tag = std::move(spec.tag);
            n.source = std::move(spec.source);
            n.title = std::move(spec.title);
            n.message = std::move(spec.message);
            n.type = spec.type;
            n.createdAt = now;
            n.updatedAt = now;
            n.toastStartTime = now;
            n.durationMs = durationMs;
            n.elapsedActiveMs = 0.0f;
            n.alpha = 0.0f;
            n.progress = progress;
            n.actions = std::move(spec.actions);
            n.visibleAsToast = spec.showToast;
            n.recordInHistory = spec.recordInHistory;
            n.read = false;
            n.hovered = false;
            n.dismiss = false;

            id = n.id;
            m_notifications.push_back(std::move(n));
        }

        enforceHistoryLimitLocked();
        wakeupCb = copyWakeupLocked();
    }

    if (wakeupCb) {
        wakeupCb();
    }
    return id;
}

uint64_t NotificationManager::beginProgress(const std::string& title, const std::string& message,
                                            const std::string& tag,
                                            std::function<void()> onCancel) {
    NotificationSpec spec;
    spec.title = title;
    spec.message = message;
    spec.type = NotificationType::Progress;
    spec.durationSeconds = 0.0f;
    spec.tag = tag;
    spec.showToast = true;
    spec.recordInHistory = true;
    spec.progress = -1.0f;
    if (onCancel) {
        NotificationAction cancelAction;
        cancelAction.label = "Cancel";
        cancelAction.onClick = std::move(onCancel);
        cancelAction.dismissOnClick = false;
        cancelAction.primary = false;
        spec.actions.push_back(std::move(cancelAction));
    }
    return notify(std::move(spec));
}

bool NotificationManager::updateProgress(uint64_t id, float progress, const std::string& message) {
    std::function<void()> wakeupCb;
    bool updated = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = std::find_if(m_notifications.begin(), m_notifications.end(),
                               [id](const Notification& n) {
                                   return n.id == id && !n.dismiss && n.type == NotificationType::Progress;
                               });
        if (it != m_notifications.end()) {
            it->progress = (progress >= 0.0f) ? std::clamp(progress, 0.0f, 1.0f) : -1.0f;
            if (!message.empty()) {
                it->message = message;
            }
            it->updatedAt = std::chrono::steady_clock::now();
            updated = true;
            wakeupCb = copyWakeupLocked();
        }
    }

    if (updated && wakeupCb) {
        wakeupCb();
    }
    return updated;
}

bool NotificationManager::completeProgress(uint64_t id,
                                           const std::string& title,
                                           const std::string& message,
                                           NotificationType finalType,
                                           float lingerSeconds,
                                           bool recordInHistory) {
    std::function<void()> wakeupCb;
    bool updated = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = std::find_if(m_notifications.begin(), m_notifications.end(),
                               [id](const Notification& n) {
                                   return n.id == id && !n.dismiss;
                               });
        if (it != m_notifications.end()) {
            const auto now = std::chrono::steady_clock::now();
            Notification& n = *it;
            if (!title.empty()) {
                n.title = title;
            }
            n.message = message;
            n.type = finalType;
            n.progress = 1.0f;
            n.actions.clear();
            n.updatedAt = now;
            n.toastStartTime = now;
            n.elapsedActiveMs = 0.0f;
            n.hovered = false;
            n.recordInHistory = recordInHistory;
            n.read = false;

            if (lingerSeconds > 0.0f) {
                n.durationMs = lingerSeconds * 1000.0f;
                n.visibleAsToast = true;
                n.alpha = std::max(n.alpha, 0.5f);
            } else if (lingerSeconds < 0.0f) {
                n.durationMs = 0.0f;
                n.visibleAsToast = true;
                n.alpha = std::max(n.alpha, 0.5f);
            } else {
                // lingerSeconds == 0.0f => dismiss toast immediately, retain in history if recordInHistory
                n.durationMs = 0.0f;
                n.visibleAsToast = false;
                n.alpha = 0.0f;
                if (!n.recordInHistory) {
                    n.dismiss = true;
                }
            }

            if (!n.dismiss) {
                std::rotate(it, it + 1, m_notifications.end());
            }
            pruneDismissedLocked();
            enforceHistoryLimitLocked();

            updated = true;
            wakeupCb = copyWakeupLocked();
        }
    }

    if (updated && wakeupCb) {
        wakeupCb();
    }
    return updated;
}

void NotificationManager::dismissToast(uint64_t id) {
    std::function<void()> wakeupCb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dismissToastLocked(id);
        pruneDismissedLocked();
        wakeupCb = copyWakeupLocked();
    }
    if (wakeupCb) {
        wakeupCb();
    }
}

void NotificationManager::dismiss(uint64_t id) {
    std::function<void()> wakeupCb;
    bool removed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = std::remove_if(m_notifications.begin(), m_notifications.end(),
                                 [id](const Notification& n) { return n.id == id; });
        if (it != m_notifications.end()) {
            m_notifications.erase(it, m_notifications.end());
            removed = true;
            wakeupCb = copyWakeupLocked();
        }
    }
    if (removed && wakeupCb) {
        wakeupCb();
    }
}

void NotificationManager::markAllRead() {
    std::function<void()> wakeupCb;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& n : m_notifications) {
            if (!n.read) {
                n.read = true;
                changed = true;
            }
        }
        if (changed) {
            wakeupCb = copyWakeupLocked();
        }
    }
    if (changed && wakeupCb) {
        wakeupCb();
    }
}

void NotificationManager::clearHistory() {
    std::function<void()> wakeupCb;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const size_t before = m_notifications.size();
        m_notifications.erase(
            std::remove_if(m_notifications.begin(), m_notifications.end(),
                           [](const Notification& n) {
                               return n.type != NotificationType::Progress;
                           }),
            m_notifications.end());
        changed = (m_notifications.size() != before);
        if (changed) {
            wakeupCb = copyWakeupLocked();
        }
    }
    if (changed && wakeupCb) {
        wakeupCb();
    }
}

void NotificationManager::clearNotifications() {
    std::function<void()> wakeupCb;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        changed = !m_notifications.empty();
        m_notifications.clear();
        if (changed) {
            wakeupCb = copyWakeupLocked();
        }
    }
    if (changed && wakeupCb) {
        wakeupCb();
    }
}

void NotificationManager::setWakeupCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_wakeupCallback = std::move(cb);
}

void NotificationManager::triggerWakeup() const {
    std::function<void()> wakeupCb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        wakeupCb = copyWakeupLocked();
    }
    if (wakeupCb) {
        wakeupCb();
    }
}

NotificationSummary NotificationManager::getSummary() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    NotificationSummary summary;
    for (auto it = m_notifications.rbegin(); it != m_notifications.rend(); ++it) {
        const Notification& n = *it;
        if (n.dismiss) continue;

        if (n.visibleAsToast) {
            ++summary.activeToastCount;
        }
        if (n.type == NotificationType::Progress) {
            if (summary.activeProgressCount == 0) {
                summary.primaryProgressText = !n.title.empty() ? n.title : n.message;
                summary.primaryProgressFraction = n.progress;
            }
            ++summary.activeProgressCount;
        } else if (n.recordInHistory) {
            ++summary.historyCount;
        }

        if (!n.read && (n.recordInHistory || n.type == NotificationType::Progress)) {
            ++summary.unreadCount;
            if (n.type == NotificationType::Error) {
                summary.hasUnreadError = true;
            } else if (n.type == NotificationType::Warning) {
                summary.hasUnreadWarning = true;
            }
        }
    }
    return summary;
}

bool NotificationManager::hasActiveNotifications() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& n : m_notifications) {
        if (n.dismiss) continue;
        if (n.visibleAsToast || n.type == NotificationType::Progress) {
            return true;
        }
    }
    return false;
}

std::vector<Notification> NotificationManager::getNotificationsSnapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_notifications;
}

void NotificationManager::advanceTimers(float deltaMs, bool suppressToasts) {
    std::lock_guard<std::mutex> lock(m_mutex);
    advanceTimersLocked(deltaMs, suppressToasts);
}

bool NotificationManager::setHovered(uint64_t id, bool hovered) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& n : m_notifications) {
        if (n.id == id && !n.dismiss) {
            n.hovered = hovered;
            if (hovered && n.visibleAsToast && !isPersistentNotification(n)) {
                n.alpha = 1.0f;
                const float maxElapsedWhenHovered = std::max(0.0f, n.durationMs - kMinUnhoverRemainingMs);
                if (n.elapsedActiveMs > maxElapsedWhenHovered) {
                    n.elapsedActiveMs = maxElapsedWhenHovered;
                }
            }
            return true;
        }
    }
    return false;
}

bool NotificationManager::triggerAction(uint64_t id, size_t actionIndex) {
    std::function<void()> callback;
    std::function<void()> wakeupCb;
    bool found = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& n : m_notifications) {
            if (n.id == id && !n.dismiss) {
                if (actionIndex < n.actions.size()) {
                    found = true;
                    callback = n.actions[actionIndex].onClick;
                    if (n.actions[actionIndex].dismissOnClick) {
                        dismissToastLocked(id);
                        pruneDismissedLocked();
                        wakeupCb = copyWakeupLocked();
                    }
                }
                break;
            }
        }
    }

    if (callback) {
        callback();
    }
    if (wakeupCb) {
        wakeupCb();
    }
    return found;
}

void NotificationManager::advanceTimersLocked(float deltaMs, bool suppressToasts) {
    if (suppressToasts) {
        return;
    }

    const float clampedDt = std::max(0.0f, deltaMs);

    for (auto& n : m_notifications) {
        if (n.dismiss || !n.visibleAsToast) {
            continue;
        }

        if (isPersistentNotification(n)) {
            n.elapsedActiveMs = std::min(kFadeInMs, n.elapsedActiveMs + clampedDt);
            n.alpha = (kFadeInMs > 0.0f) ? std::clamp(n.elapsedActiveMs / kFadeInMs, 0.0f, 1.0f) : 1.0f;
            continue;
        }

        if (n.hovered) {
            n.alpha = 1.0f;
            const float maxElapsedWhenHovered = std::max(0.0f, n.durationMs - kMinUnhoverRemainingMs);
            if (n.elapsedActiveMs > maxElapsedWhenHovered) {
                n.elapsedActiveMs = maxElapsedWhenHovered;
            }
            continue;
        }

        n.elapsedActiveMs += clampedDt;
        if (n.elapsedActiveMs >= n.durationMs) {
            n.visibleAsToast = false;
            n.alpha = 0.0f;
            n.hovered = false;
            if (!n.recordInHistory) {
                n.dismiss = true;
            }
            continue;
        }

        const float fadeIn = (kFadeInMs > 0.0f && n.elapsedActiveMs < kFadeInMs)
            ? (n.elapsedActiveMs / kFadeInMs)
            : 1.0f;
        const float remaining = n.durationMs - n.elapsedActiveMs;
        const float fadeOut = (kFadeOutMs > 0.0f && remaining < kFadeOutMs)
            ? (remaining / kFadeOutMs)
            : 1.0f;
        n.alpha = std::clamp(std::min(fadeIn, fadeOut), 0.0f, 1.0f);
    }

    pruneDismissedLocked();
}

void NotificationManager::dismissToastLocked(uint64_t id) {
    for (auto& n : m_notifications) {
        if (n.id == id && !n.dismiss) {
            n.visibleAsToast = false;
            n.hovered = false;
            n.alpha = 0.0f;
            if (!n.recordInHistory && n.type != NotificationType::Progress) {
                n.dismiss = true;
            }
            break;
        }
    }
}

void NotificationManager::pruneDismissedLocked() {
    m_notifications.erase(
        std::remove_if(m_notifications.begin(), m_notifications.end(),
                       [](const Notification& n) {
                           return n.dismiss ||
                                  (!n.visibleAsToast && !n.recordInHistory && n.type != NotificationType::Progress);
                       }),
        m_notifications.end());
}

void NotificationManager::enforceHistoryLimitLocked() {
    size_t historyCount = 0;
    for (const auto& n : m_notifications) {
        if (!n.dismiss && n.type != NotificationType::Progress && n.recordInHistory) {
            ++historyCount;
        }
    }

    while (historyCount > kMaxHistoryEntries) {
        // Prefer evicting the oldest non-Progress history entry that is no longer shown as a toast
        auto victim = m_notifications.end();
        for (auto it = m_notifications.begin(); it != m_notifications.end(); ++it) {
            if (!it->dismiss && it->type != NotificationType::Progress && it->recordInHistory && !it->visibleAsToast) {
                victim = it;
                break;
            }
        }
        if (victim == m_notifications.end()) {
            for (auto it = m_notifications.begin(); it != m_notifications.end(); ++it) {
                if (!it->dismiss && it->type != NotificationType::Progress && it->recordInHistory) {
                    victim = it;
                    break;
                }
            }
        }
        if (victim == m_notifications.end()) {
            break;
        }
        m_notifications.erase(victim);
        --historyCount;
    }
}

std::function<void()> NotificationManager::copyWakeupLocked() const {
    return m_wakeupCallback;
}

void NotificationManager::draw(float bottomOffset, float dpiScale, bool suppressToasts) {
    const float clampedScale = std::max(0.5f, dpiScale);
    const float deltaMs = std::clamp(ImGui::GetIO().DeltaTime * 1000.0f, 0.0f, 100.0f);

    std::vector<Notification> visibleToasts;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        advanceTimersLocked(deltaMs, suppressToasts);
        if (suppressToasts || m_notifications.empty()) {
            return;
        }

        visibleToasts.reserve(kMaxVisibleToasts);
        // Priority 1: Active Progress toasts (newest first)
        for (auto it = m_notifications.rbegin(); it != m_notifications.rend(); ++it) {
            if (visibleToasts.size() >= kMaxVisibleToasts) break;
            if (!it->dismiss && it->visibleAsToast && it->type == NotificationType::Progress) {
                visibleToasts.push_back(*it);
            }
        }
        // Priority 2: Other visible toasts (newest first)
        for (auto it = m_notifications.rbegin(); it != m_notifications.rend(); ++it) {
            if (visibleToasts.size() >= kMaxVisibleToasts) break;
            if (!it->dismiss && it->visibleAsToast && it->type != NotificationType::Progress) {
                visibleToasts.push_back(*it);
            }
        }
    }

    if (visibleToasts.empty()) {
        return;
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    if (!viewport) {
        return;
    }

    const float outerMargin = std::round(14.0f * clampedScale);
    const float stackGap = std::round(8.0f * clampedScale);
    const float toastWidth = std::round(360.0f * clampedScale);
    const float rounding = std::round(4.0f * clampedScale);
    const float accentWidth = std::max(3.0f, std::round(3.0f * clampedScale));
    const float iconSize = std::round(14.0f * clampedScale);
    const float iconGap = std::round(8.0f * clampedScale);
    const float contentIndent = iconSize + iconGap;

    ImVec2 nextWindowPos(viewport->WorkPos.x + viewport->WorkSize.x - outerMargin,
                         viewport->WorkPos.y + viewport->WorkSize.y - bottomOffset - outerMargin);

    const theme::ThemePalette& palette = theme::getActiveThemePalette();
    ImVec4 winBg = ImGui::GetStyle().Colors[ImGuiCol_PopupBg];
    winBg.w = 0.97f;
    const double timeSec = ImGui::GetTime();

    std::vector<std::pair<uint64_t, bool>> hoveredUpdates;
    std::vector<uint64_t> dismissToastIds;
    std::vector<std::pair<uint64_t, size_t>> clickedActions;
    hoveredUpdates.reserve(visibleToasts.size());

    char windowIdBuffer[48];

    for (const Notification& n : visibleToasts) {
        const float winAlpha = std::clamp(n.alpha, 0.05f, 1.0f);
        const ImVec4 typeColor = getNotificationColor(n.type, palette);

        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, winAlpha);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, rounding);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                            ImVec2(std::round(12.0f * clampedScale), std::round(9.0f * clampedScale)));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, winBg);
        ImGui::PushStyleColor(ImGuiCol_Border, palette.borderStrong);

        std::snprintf(windowIdBuffer, sizeof(windowIdBuffer), "##Notify%" PRIu64, n.id);

        const ImGuiWindowFlags flags =
            ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoDocking;

        ImGui::SetNextWindowPos(nextWindowPos, ImGuiCond_Always, ImVec2(1.0f, 1.0f));
        ImGui::SetNextWindowSizeConstraints(ImVec2(toastWidth, 0.0f), ImVec2(toastWidth, FLT_MAX));

        if (ImGui::Begin(windowIdBuffer, nullptr, flags)) {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 winPos = ImGui::GetWindowPos();
            const ImVec2 winSize = ImGui::GetWindowSize();

            if (dl) {
                ImVec4 stripCol = typeColor;
                stripCol.w *= winAlpha;
                dl->AddRectFilled(winPos,
                                  ImVec2(winPos.x + accentWidth, winPos.y + winSize.y),
                                  ImGui::GetColorU32(stripCol),
                                  rounding,
                                  ImDrawFlags_RoundCornersLeft);
            }

            const float contentStartX = ImGui::GetCursorPosX() + std::round(2.0f * clampedScale);
            const float contentMaxX = ImGui::GetWindowContentRegionMax().x;
            const float closeBtnSize = std::max(16.0f * clampedScale, ImGui::GetTextLineHeight());

            // Percentage text for determinate progress
            char pctBuf[16] = {};
            float pctWidth = 0.0f;
            if (n.type == NotificationType::Progress && n.progress >= 0.0f) {
                std::snprintf(pctBuf, sizeof(pctBuf), "%.0f%%", std::round(n.progress * 100.0f));
                pctWidth = ImGui::CalcTextSize(pctBuf).x + std::round(8.0f * clampedScale);
            }

            // Header row: semantic icon + title + optional % + close button
            const float headerTopY = ImGui::GetCursorPosY();
            const ImVec2 headerScreenPos = ImGui::GetCursorScreenPos();
            const float lineH = ImGui::GetTextLineHeight();
            if (dl) {
                const ImVec2 iconCenter(headerScreenPos.x + std::round(2.0f * clampedScale) + iconSize * 0.5f,
                                        headerScreenPos.y + lineH * 0.5f);
                drawNotificationIcon(dl, iconCenter, iconSize, n.type,
                                     ImGui::GetColorU32(typeColor), timeSec);
            }

            ImGui::SetCursorPosX(contentStartX + contentIndent);
            const float titleWrapX = std::max(contentStartX + contentIndent + 40.0f,
                                              contentMaxX - closeBtnSize - pctWidth - std::round(6.0f * clampedScale));
            ImGui::PushStyleColor(ImGuiCol_Text, palette.textPrimary);
            ImGui::PushTextWrapPos(titleWrapX);
            ImGui::TextUnformatted(n.title.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            const float afterTitleY = ImGui::GetCursorPosY();

            if (pctWidth > 0.0f) {
                ImGui::SetCursorPos(ImVec2(contentMaxX - closeBtnSize - pctWidth, headerTopY));
                ImGui::PushStyleColor(ImGuiCol_Text, palette.textMuted);
                ImGui::TextUnformatted(pctBuf);
                ImGui::PopStyleColor();
            }

            ImGui::SetCursorPos(ImVec2(contentMaxX - closeBtnSize, headerTopY));
            if (ui_icons::closeIconButton("##dismiss_notify", closeBtnSize,
                                          ImGui::GetColorU32(palette.textMuted))) {
                dismissToastIds.push_back(n.id);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(n.type == NotificationType::Progress
                                      ? "Hide toast (task continues in Status Bar)"
                                      : "Dismiss");
            }

            ImGui::SetCursorPosY(std::max(afterTitleY, headerTopY + closeBtnSize));

            // Optional source metadata
            if (!n.source.empty()) {
                ImGui::SetCursorPosX(contentStartX + contentIndent);
                ImGui::PushStyleColor(ImGuiCol_Text, palette.textDisabled);
                ImGui::TextUnformatted(n.source.c_str());
                ImGui::PopStyleColor();
            }

            // Body message
            if (!n.message.empty()) {
                ImGui::Dummy(ImVec2(0.0f, std::round(2.0f * clampedScale)));
                ImGui::SetCursorPosX(contentStartX + contentIndent);
                ImGui::PushStyleColor(ImGuiCol_Text, palette.textMuted);
                ImGui::PushTextWrapPos(contentMaxX);
                ImGui::TextUnformatted(n.message.c_str());
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
            }

            // Progress bar
            if (n.type == NotificationType::Progress) {
                ImGui::Dummy(ImVec2(0.0f, std::round(6.0f * clampedScale)));
                ImGui::SetCursorPosX(contentStartX + contentIndent);
                const float barW = std::max(40.0f, contentMaxX - (contentStartX + contentIndent));
                const float barH = std::max(3.0f, std::round(4.0f * clampedScale));
                const ImVec2 barPos = ImGui::GetCursorScreenPos();
                ImGui::Dummy(ImVec2(barW, barH));
                drawSlimProgressBar(dl, barPos, barW, barH, n.progress, timeSec, palette);
            }

            // Action buttons row (right-aligned)
            if (!n.actions.empty()) {
                ImGui::Dummy(ImVec2(0.0f, std::round(6.0f * clampedScale)));
                const float padX = std::round(8.0f * clampedScale);
                const float padY = std::round(3.0f * clampedScale);
                const float spacing = std::round(6.0f * clampedScale);
                const float actionsW = computeActionRowWidth(n.actions, clampedScale);
                const float startX = std::max(contentStartX + contentIndent, contentMaxX - actionsW);
                ImGui::SetCursorPosX(startX);

                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(padX, padY));
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(spacing, 0.0f));
                for (size_t i = 0; i < n.actions.size(); ++i) {
                    if (i > 0) ImGui::SameLine();
                    const NotificationAction& act = n.actions[i];
                    ImGui::PushID(static_cast<int>(i));
                    if (act.primary) {
                        ImGui::PushStyleColor(ImGuiCol_Button, palette.accent);
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, palette.accentHover);
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive, palette.accentActive);
                        ImGui::PushStyleColor(ImGuiCol_Text, ui_icons::contrastingTextColor(palette.accent));
                    } else {
                        ImGui::PushStyleColor(ImGuiCol_Button, palette.buttonBg);
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, palette.buttonHover);
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive, palette.buttonActive);
                        ImGui::PushStyleColor(ImGuiCol_Text, palette.textPrimary);
                    }
                    if (ImGui::Button(act.label.c_str())) {
                        clickedActions.emplace_back(n.id, i);
                    }
                    ImGui::PopStyleColor(4);
                    ImGui::PopID();
                }
                ImGui::PopStyleVar(2);
            }

            const bool winHovered = ImGui::IsWindowHovered(
                ImGuiHoveredFlags_AllowWhenBlockedByActiveItem | ImGuiHoveredFlags_ChildWindows);
            hoveredUpdates.emplace_back(n.id, winHovered);

            nextWindowPos.y -= (ImGui::GetWindowHeight() + stackGap);
        }
        ImGui::End();

        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(4);
    }

    // Apply hover updates, toast dismissals, and collect action callbacks under lock
    std::vector<std::function<void()>> callbacksToRun;
    std::function<void()> wakeupCb;
    bool notifyWakeup = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& [id, hovered] : hoveredUpdates) {
            for (auto& n : m_notifications) {
                if (n.id == id && !n.dismiss) {
                    n.hovered = hovered;
                    break;
                }
            }
        }
        for (uint64_t id : dismissToastIds) {
            dismissToastLocked(id);
            notifyWakeup = true;
        }
        for (const auto& [id, actionIdx] : clickedActions) {
            for (auto& n : m_notifications) {
                if (n.id == id && !n.dismiss && actionIdx < n.actions.size()) {
                    if (n.actions[actionIdx].onClick) {
                        callbacksToRun.push_back(n.actions[actionIdx].onClick);
                    }
                    if (n.actions[actionIdx].dismissOnClick) {
                        dismissToastLocked(id);
                        notifyWakeup = true;
                    }
                    break;
                }
            }
        }
        pruneDismissedLocked();
        if (notifyWakeup) {
            wakeupCb = copyWakeupLocked();
        }
    }

    // Invoke action callbacks strictly outside m_mutex on the UI thread
    for (auto& cb : callbacksToRun) {
        if (cb) cb();
    }
    if (notifyWakeup && wakeupCb) {
        wakeupCb();
    }
}

void NotificationManager::drawCenterPopover(bool& isOpen, float bottomOffset, float dpiScale,
                                            bool openedThisFrame,
                                            ImVec2 excludeClickMin, ImVec2 excludeClickMax) {
    if (!isOpen) {
        return;
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    if (!viewport) {
        return;
    }

    // Opening / viewing the Notification Center marks all entries read
    markAllRead();

    std::vector<Notification> activeProgress;
    std::vector<Notification> historyItems;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto it = m_notifications.rbegin(); it != m_notifications.rend(); ++it) {
            if (it->dismiss) continue;
            if (it->type == NotificationType::Progress) {
                activeProgress.push_back(*it);
            } else if (it->recordInHistory) {
                historyItems.push_back(*it);
            }
        }
    }

    const float clampedScale = std::max(0.5f, dpiScale);
    const float margin = std::round(8.0f * clampedScale);
    const float width = std::round(400.0f * clampedScale);
    const float maxHeight = std::min(std::round(460.0f * clampedScale),
                                     std::max(180.0f * clampedScale,
                                              viewport->WorkSize.y - bottomOffset - std::round(40.0f * clampedScale)));
    const float rounding = std::round(4.0f * clampedScale);
    const float accentW = std::max(3.0f, std::round(3.0f * clampedScale));
    const float iconSize = std::round(14.0f * clampedScale);
    const float iconGap = std::round(8.0f * clampedScale);
    const float contentIndent = iconSize + iconGap;

    const ImVec2 anchorPos(viewport->WorkPos.x + viewport->WorkSize.x - margin,
                           viewport->WorkPos.y + viewport->WorkSize.y - bottomOffset - margin);

    const theme::ThemePalette& palette = theme::getActiveThemePalette();
    ImVec4 popBg = ImGui::GetStyle().Colors[ImGuiCol_PopupBg];
    popBg.w = 0.98f;
    const double timeSec = ImGui::GetTime();
    const auto now = std::chrono::steady_clock::now();

    ImGui::SetNextWindowPos(anchorPos, ImGuiCond_Always, ImVec2(1.0f, 1.0f));
    const bool isEmpty = activeProgress.empty() && historyItems.empty();
    const float targetHeight = isEmpty ? std::round(118.0f * clampedScale) : maxHeight;
    ImGui::SetNextWindowSize(ImVec2(width, targetHeight), ImGuiCond_Always);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(std::round(12.0f * clampedScale), std::round(10.0f * clampedScale)));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, popBg);
    ImGui::PushStyleColor(ImGuiCol_Border, palette.borderStrong);

    const ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoDocking |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse;

    bool clearHistoryRequested = false;
    std::vector<uint64_t> dismissIds;
    std::vector<std::pair<uint64_t, size_t>> clickedActions;

    if (ImGui::Begin("##NotificationCenterPopover", nullptr, flags)) {
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        const float contentMaxX = ImGui::GetWindowContentRegionMax().x;
        const float closeBtnSize = std::max(18.0f * clampedScale, ImGui::GetTextLineHeight() + 2.0f);

        // --- Header bar ---
        const size_t totalCount = activeProgress.size() + historyItems.size();
        const float headerY = ImGui::GetCursorPosY();
        ImGui::PushStyleColor(ImGuiCol_Text, palette.textPrimary);
        if (totalCount > 0) {
            ImGui::Text("Notifications (%zu)", totalCount);
        } else {
            ImGui::TextUnformatted("Notifications");
        }
        ImGui::PopStyleColor();

        const char* clearLabel = "Clear All";
        const float clearPadX = std::round(7.0f * clampedScale);
        const float clearBtnW = ImGui::CalcTextSize(clearLabel).x + clearPadX * 2.0f;
        const float clearGap = std::round(6.0f * clampedScale);

        ImGui::SetCursorPos(ImVec2(contentMaxX - closeBtnSize - clearGap - clearBtnW, headerY - 1.0f));
        ImGui::BeginDisabled(historyItems.empty());
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(clearPadX, std::round(2.0f * clampedScale)));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, palette.buttonHover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, palette.buttonActive);
        if (ImGui::Button(clearLabel)) {
            clearHistoryRequested = true;
        }
        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar();
        ImGui::EndDisabled();

        ImGui::SetCursorPos(ImVec2(contentMaxX - closeBtnSize, headerY - 1.0f));
        if (ui_icons::closeIconButton("##nc_close_btn", closeBtnSize, ImGui::GetColorU32(palette.textMuted))) {
            isOpen = false;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Close Notification Center (Esc)");
        }

        ImGui::SetCursorPosY(headerY + closeBtnSize + std::round(4.0f * clampedScale));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, std::round(4.0f * clampedScale)));

        auto drawItemCard = [&](const Notification& n, bool isProgressCard) {
            ImGui::PushID(static_cast<int>(n.id & 0x7FFFFFFF));
            ImGui::PushID(static_cast<int>((n.id >> 31) & 0x7FFFFFFF));

            const ImVec4 typeColor = getNotificationColor(n.type, palette);
            const float cardPadX = std::round(10.0f * clampedScale);
            const float cardPadY = std::round(7.0f * clampedScale);
            const float availW = ImGui::GetContentRegionAvail().x;

            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 cardMin = ImGui::GetCursorScreenPos();
            // Reserve draw-list channel so card background draws behind card widgets
            if (dl) {
                dl->ChannelsSplit(2);
                dl->ChannelsSetCurrent(1);
            }

            ImGui::BeginGroup();
            const float innerStartX = ImGui::GetCursorPosX() + accentW + cardPadX - std::round(2.0f * clampedScale);
            const float innerRightX = ImGui::GetCursorPosX() + availW - cardPadX;
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + cardPadY);

            const float rowTopY = ImGui::GetCursorPosY();
            const ImVec2 rowScreenPos = ImGui::GetCursorScreenPos();
            const float lineH = ImGui::GetTextLineHeight();
            const float itemCloseSz = std::max(14.0f * clampedScale, lineH);

            if (dl) {
                const ImVec2 iconCenter(rowScreenPos.x + accentW + cardPadX - std::round(2.0f * clampedScale) + iconSize * 0.5f,
                                        rowScreenPos.y + lineH * 0.5f);
                drawNotificationIcon(dl, iconCenter, iconSize, n.type,
                                     ImGui::GetColorU32(typeColor), timeSec);
            }

            // Right metadata: percentage (for progress) or relative time + dismiss X (for history)
            std::string rightMeta;
            if (isProgressCard) {
                if (n.progress >= 0.0f) {
                    char pctBuf[16];
                    std::snprintf(pctBuf, sizeof(pctBuf), "%.0f%%", std::round(n.progress * 100.0f));
                    rightMeta = pctBuf;
                }
            } else {
                rightMeta = formatRelativeTime(now - n.updatedAt);
            }
            const float metaW = rightMeta.empty() ? 0.0f : (ImGui::CalcTextSize(rightMeta.c_str()).x + std::round(6.0f * clampedScale));
            const float showCloseW = isProgressCard ? 0.0f : (itemCloseSz + std::round(4.0f * clampedScale));

            ImGui::SetCursorPosX(innerStartX + contentIndent);
            const float titleWrapX = std::max(innerStartX + contentIndent + 40.0f,
                                              innerRightX - metaW - showCloseW);
            ImGui::PushStyleColor(ImGuiCol_Text, palette.textPrimary);
            ImGui::PushTextWrapPos(titleWrapX);
            ImGui::TextUnformatted(n.title.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            const float afterTitleY = ImGui::GetCursorPosY();

            if (!rightMeta.empty()) {
                ImGui::SetCursorPos(ImVec2(innerRightX - showCloseW - metaW + std::round(2.0f * clampedScale), rowTopY));
                ImGui::PushStyleColor(ImGuiCol_Text, palette.textDisabled);
                ImGui::TextUnformatted(rightMeta.c_str());
                ImGui::PopStyleColor();
            }

            if (!isProgressCard) {
                ImGui::SetCursorPos(ImVec2(innerRightX - itemCloseSz, rowTopY));
                if (ui_icons::closeIconButton("##nc_item_dismiss", itemCloseSz,
                                              ImGui::GetColorU32(palette.textMuted))) {
                    dismissIds.push_back(n.id);
                }
            }

            ImGui::SetCursorPosY(std::max(afterTitleY, rowTopY + itemCloseSz));

            if (!n.source.empty()) {
                ImGui::SetCursorPosX(innerStartX + contentIndent);
                ImGui::PushStyleColor(ImGuiCol_Text, palette.textDisabled);
                ImGui::TextUnformatted(n.source.c_str());
                ImGui::PopStyleColor();
            }

            if (!n.message.empty()) {
                ImGui::Dummy(ImVec2(0.0f, std::round(2.0f * clampedScale)));
                ImGui::SetCursorPosX(innerStartX + contentIndent);
                ImGui::PushStyleColor(ImGuiCol_Text, palette.textMuted);
                ImGui::PushTextWrapPos(innerRightX);
                ImGui::TextUnformatted(n.message.c_str());
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
            }

            if (isProgressCard) {
                ImGui::Dummy(ImVec2(0.0f, std::round(5.0f * clampedScale)));
                ImGui::SetCursorPosX(innerStartX + contentIndent);
                const float barW = std::max(40.0f, innerRightX - (innerStartX + contentIndent));
                const float barH = std::max(3.0f, std::round(4.0f * clampedScale));
                const ImVec2 barPos = ImGui::GetCursorScreenPos();
                ImGui::Dummy(ImVec2(barW, barH));
                drawSlimProgressBar(dl, barPos, barW, barH, n.progress, timeSec, palette);
            }

            if (!n.actions.empty()) {
                ImGui::Dummy(ImVec2(0.0f, std::round(5.0f * clampedScale)));
                const float padX = std::round(8.0f * clampedScale);
                const float padY = std::round(2.0f * clampedScale);
                const float spacing = std::round(6.0f * clampedScale);
                const float actionsW = computeActionRowWidth(n.actions, clampedScale);
                const float startX = std::max(innerStartX + contentIndent, innerRightX - actionsW);
                ImGui::SetCursorPosX(startX);

                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(padX, padY));
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(spacing, 0.0f));
                for (size_t i = 0; i < n.actions.size(); ++i) {
                    if (i > 0) ImGui::SameLine();
                    const NotificationAction& act = n.actions[i];
                    ImGui::PushID(static_cast<int>(i));
                    if (act.primary) {
                        ImGui::PushStyleColor(ImGuiCol_Button, palette.accent);
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, palette.accentHover);
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive, palette.accentActive);
                        ImGui::PushStyleColor(ImGuiCol_Text, ui_icons::contrastingTextColor(palette.accent));
                    } else {
                        ImGui::PushStyleColor(ImGuiCol_Button, palette.buttonBg);
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, palette.buttonHover);
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive, palette.buttonActive);
                        ImGui::PushStyleColor(ImGuiCol_Text, palette.textPrimary);
                    }
                    if (ImGui::Button(act.label.c_str())) {
                        clickedActions.emplace_back(n.id, i);
                    }
                    ImGui::PopStyleColor(4);
                    ImGui::PopID();
                }
                ImGui::PopStyleVar(2);
            }

            ImGui::Dummy(ImVec2(availW, cardPadY));
            ImGui::EndGroup();

            const ImVec2 cardMax(cardMin.x + availW, ImGui::GetItemRectMax().y);
            if (dl) {
                dl->ChannelsSetCurrent(0);
                dl->AddRectFilled(cardMin, cardMax, ImGui::GetColorU32(palette.panelBg), rounding);
                dl->AddRectFilled(cardMin, ImVec2(cardMin.x + accentW, cardMax.y),
                                  ImGui::GetColorU32(typeColor), rounding, ImDrawFlags_RoundCornersLeft);
                dl->AddRect(cardMin, cardMax, ImGui::GetColorU32(palette.border), rounding, 0, 1.0f);
                dl->ChannelsMerge();
            }

            ImGui::Dummy(ImVec2(0.0f, std::round(6.0f * clampedScale)));
            ImGui::PopID();
            ImGui::PopID();
        };

        if (isEmpty) {
            const char* emptyMsg = "No notifications";
            const ImVec2 txtSz = ImGui::CalcTextSize(emptyMsg);
            const ImVec2 avail = ImGui::GetContentRegionAvail();
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (avail.x - txtSz.x) * 0.5f));
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + std::max(0.0f, (avail.y - txtSz.y) * 0.4f));
            ImGui::PushStyleColor(ImGuiCol_Text, palette.textMuted);
            ImGui::TextUnformatted(emptyMsg);
            ImGui::PopStyleColor();
        } else {
            // Pinned active progress section (capped so history stays reachable)
            if (!activeProgress.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, palette.textMuted);
                ImGui::TextUnformatted("ACTIVE TASKS");
                ImGui::PopStyleColor();
                ImGui::Dummy(ImVec2(0.0f, std::round(3.0f * clampedScale)));

                const float maxActiveH = historyItems.empty()
                    ? ImGui::GetContentRegionAvail().y
                    : std::min(std::round(170.0f * clampedScale), ImGui::GetContentRegionAvail().y * 0.45f);
                if (ImGui::BeginChild("##nc_active_scroll", ImVec2(0.0f, maxActiveH), ImGuiChildFlags_None)) {
                    for (const Notification& n : activeProgress) {
                        drawItemCard(n, /*isProgressCard=*/true);
                    }
                }
                ImGui::EndChild();

                if (!historyItems.empty()) {
                    ImGui::Separator();
                    ImGui::Dummy(ImVec2(0.0f, std::round(4.0f * clampedScale)));
                }
            }

            // Scrollable history list (newest first)
            if (!historyItems.empty()) {
                const float histH = std::max(40.0f * clampedScale, ImGui::GetContentRegionAvail().y);
                if (ImGui::BeginChild("##nc_history_scroll", ImVec2(0.0f, histH), ImGuiChildFlags_None)) {
                    for (const Notification& n : historyItems) {
                        drawItemCard(n, /*isProgressCard=*/false);
                    }
                }
                ImGui::EndChild();
            }
        }

        // Close on Escape or outside click (ignore the click that opened it this frame and
        // clicks on the Status Bar toggle buttons so button release cleanly toggles closed)
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            isOpen = false;
        } else if (!openedThisFrame &&
                   (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) &&
                   !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
            const ImVec2 mousePos = ImGui::GetIO().MousePos;
            const bool insidePopover =
                mousePos.x >= winPos.x && mousePos.x <= winPos.x + winSize.x &&
                mousePos.y >= winPos.y && mousePos.y <= winPos.y + winSize.y;
            const bool insideToggle =
                (excludeClickMax.x > excludeClickMin.x && excludeClickMax.y > excludeClickMin.y) &&
                mousePos.x >= excludeClickMin.x && mousePos.x <= excludeClickMax.x &&
                mousePos.y >= excludeClickMin.y && mousePos.y <= excludeClickMax.y;
            if (!insidePopover && !insideToggle) {
                isOpen = false;
            }
        }
    }
    ImGui::End();

    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);

    // Apply mutations and invoke action callbacks outside m_mutex
    if (clearHistoryRequested) {
        clearHistory();
    }
    for (uint64_t id : dismissIds) {
        dismiss(id);
    }

    std::vector<std::function<void()>> callbacksToRun;
    std::function<void()> wakeupCb;
    bool notifyWakeup = false;
    if (!clickedActions.empty()) {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& [id, actionIdx] : clickedActions) {
            for (auto& n : m_notifications) {
                if (n.id == id && !n.dismiss && actionIdx < n.actions.size()) {
                    if (n.actions[actionIdx].onClick) {
                        callbacksToRun.push_back(n.actions[actionIdx].onClick);
                    }
                    if (n.actions[actionIdx].dismissOnClick) {
                        dismissToastLocked(id);
                        notifyWakeup = true;
                    }
                    break;
                }
            }
        }
        pruneDismissedLocked();
        if (notifyWakeup) {
            wakeupCb = copyWakeupLocked();
        }
    }

    for (auto& cb : callbacksToRun) {
        if (cb) cb();
    }
    if (notifyWakeup && wakeupCb) {
        wakeupCb();
    }
}
