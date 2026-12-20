#include <gtest/gtest.h>

#include "services/NotificationManager.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace {

class NotificationManagerUnitTest : public ::testing::Test {
protected:
    void SetUp() override {
        auto& nm = NotificationManager::instance();
        nm.setWakeupCallback(nullptr);
        nm.clearNotifications();
    }

    void TearDown() override {
        auto& nm = NotificationManager::instance();
        nm.setWakeupCallback(nullptr);
        nm.clearNotifications();
    }
};

const Notification* findById(const std::vector<Notification>& list, uint64_t id) {
    for (const auto& n : list) {
        if (n.id == id) return &n;
    }
    return nullptr;
}

} // namespace

TEST_F(NotificationManagerUnitTest, DefaultDurationsByType) {
    EXPECT_FLOAT_EQ(NotificationManager::defaultDurationSeconds(NotificationType::Info), 5.0f);
    EXPECT_FLOAT_EQ(NotificationManager::defaultDurationSeconds(NotificationType::Success), 4.5f);
    EXPECT_FLOAT_EQ(NotificationManager::defaultDurationSeconds(NotificationType::Warning), 7.0f);
    EXPECT_FLOAT_EQ(NotificationManager::defaultDurationSeconds(NotificationType::Error), 8.0f);
    EXPECT_FLOAT_EQ(NotificationManager::defaultDurationSeconds(NotificationType::Progress), 0.0f);

    auto& nm = NotificationManager::instance();
    const uint64_t idWarn = nm.addNotification("Warn", "Warning msg", NotificationType::Warning);
    const uint64_t idErr = nm.addNotification("Err", "Error msg", NotificationType::Error);
    const uint64_t idPersist = nm.addNotification("Persist", "Stay open", NotificationType::Info, 0.0f);

    const auto snap = nm.getNotificationsSnapshot();
    ASSERT_NE(findById(snap, idWarn), nullptr);
    EXPECT_FLOAT_EQ(findById(snap, idWarn)->durationMs, 7000.0f);
    ASSERT_NE(findById(snap, idErr), nullptr);
    EXPECT_FLOAT_EQ(findById(snap, idErr)->durationMs, 8000.0f);
    ASSERT_NE(findById(snap, idPersist), nullptr);
    EXPECT_FLOAT_EQ(findById(snap, idPersist)->durationMs, 0.0f);
}

TEST_F(NotificationManagerUnitTest, TagDeduplicationUpdatesInPlaceAndMovesToTop) {
    auto& nm = NotificationManager::instance();

    NotificationSpec first;
    first.title = "Sync";
    first.message = "Step 1";
    first.type = NotificationType::Info;
    first.tag = "sync_job";
    first.durationSeconds = 5.0f;
    const uint64_t id1 = nm.notify(first);

    const uint64_t idOther = nm.addNotification("Other", "Middle entry", NotificationType::Info, 5.0f);

    // Advance timer and mark read before updating the tagged entry
    nm.advanceTimers(2000.0f);
    nm.markAllRead();
    nm.dismissToast(id1);

    NotificationSpec updated;
    updated.title = "Sync";
    updated.message = "Step 2";
    updated.type = NotificationType::Success;
    updated.tag = "sync_job";
    updated.source = "Project Loader";
    updated.durationSeconds = 4.0f;
    updated.showToast = true;
    const uint64_t id2 = nm.notify(updated);

    EXPECT_EQ(id1, id2);
    const auto snap = nm.getNotificationsSnapshot();
    ASSERT_EQ(snap.size(), 2u);
    EXPECT_EQ(snap[0].id, idOther);
    EXPECT_EQ(snap[1].id, id1); // Moved to back (top of history)
    EXPECT_EQ(snap[1].message, "Step 2");
    EXPECT_EQ(snap[1].type, NotificationType::Success);
    EXPECT_EQ(snap[1].source, "Project Loader");
    EXPECT_FLOAT_EQ(snap[1].elapsedActiveMs, 0.0f);
    EXPECT_TRUE(snap[1].visibleAsToast);
    EXPECT_FALSE(snap[1].read);
}

TEST_F(NotificationManagerUnitTest, ProgressLifecycleAndCompletionModes) {
    auto& nm = NotificationManager::instance();
    bool cancelCalled = false;

    const uint64_t pid = nm.beginProgress(
        "Loading GTNH",
        "Reading manifest...",
        "load_gtnh",
        [&]() { cancelCalled = true; });
    ASSERT_NE(pid, 0u);

    auto summary = nm.getSummary();
    EXPECT_EQ(summary.activeProgressCount, 1u);
    EXPECT_EQ(summary.activeToastCount, 1u);
    EXPECT_EQ(summary.primaryProgressText, "Loading GTNH");
    EXPECT_LT(summary.primaryProgressFraction, 0.0f);
    EXPECT_TRUE(nm.hasActiveNotifications());

    // Update progress (including clamping > 1)
    EXPECT_TRUE(nm.updateProgress(pid, 0.42f, "Validating recipes..."));
    summary = nm.getSummary();
    EXPECT_FLOAT_EQ(summary.primaryProgressFraction, 0.42f);

    EXPECT_TRUE(nm.updateProgress(pid, 1.8f));
    summary = nm.getSummary();
    EXPECT_FLOAT_EQ(summary.primaryProgressFraction, 1.0f);

    // Triggering the auto-created Cancel action invokes onCancel without hiding toast
    EXPECT_TRUE(nm.triggerAction(pid, 0));
    EXPECT_TRUE(cancelCalled);
    EXPECT_EQ(nm.getSummary().activeProgressCount, 1u);

    // Complete with positive linger -> transitions to Success, clears actions, stays visible as toast
    EXPECT_TRUE(nm.completeProgress(pid, "GTNH Loaded", "225k recipes ready", NotificationType::Success, 3.0f));
    EXPECT_FALSE(nm.updateProgress(pid, 0.5f)); // No longer a Progress entry

    summary = nm.getSummary();
    EXPECT_EQ(summary.activeProgressCount, 0u);
    EXPECT_EQ(summary.activeToastCount, 1u);
    EXPECT_EQ(summary.historyCount, 1u);

    const auto snap = nm.getNotificationsSnapshot();
    const Notification* n = findById(snap, pid);
    ASSERT_NE(n, nullptr);
    EXPECT_EQ(n->type, NotificationType::Success);
    EXPECT_EQ(n->title, "GTNH Loaded");
    EXPECT_EQ(n->message, "225k recipes ready");
    EXPECT_TRUE(n->actions.empty());
    EXPECT_FLOAT_EQ(n->durationMs, 3000.0f);

    // Complete with lingerSeconds == 0 -> immediately hides toast, keeps in history
    const uint64_t pid2 = nm.beginProgress("Quick Task", "Working...");
    EXPECT_TRUE(nm.completeProgress(pid2, "Quick Task Done", "Silent finish", NotificationType::Info, 0.0f));
    const auto snap2 = nm.getNotificationsSnapshot();
    const Notification* n2 = findById(snap2, pid2);
    ASSERT_NE(n2, nullptr);
    EXPECT_FALSE(n2->visibleAsToast);
    EXPECT_TRUE(n2->recordInHistory);
}

TEST_F(NotificationManagerUnitTest, HistoryEvictionPreservesActiveProgress) {
    auto& nm = NotificationManager::instance();

    const uint64_t p1 = nm.beginProgress("Task A", "Running...");
    const uint64_t p2 = nm.beginProgress("Task B", "Running...");

    constexpr size_t kTotalNonProgress = NotificationManager::kMaxHistoryEntries + 25;
    std::vector<uint64_t> ids;
    ids.reserve(kTotalNonProgress);
    for (size_t i = 0; i < kTotalNonProgress; ++i) {
        ids.push_back(nm.addNotification("Notice " + std::to_string(i), "Body", NotificationType::Info, 5.0f));
    }

    const auto summary = nm.getSummary();
    EXPECT_EQ(summary.activeProgressCount, 2u);
    EXPECT_EQ(summary.historyCount, NotificationManager::kMaxHistoryEntries);

    const auto snap = nm.getNotificationsSnapshot();
    EXPECT_NE(findById(snap, p1), nullptr);
    EXPECT_NE(findById(snap, p2), nullptr);
    // Oldest entries should have been evicted; newest retained
    EXPECT_EQ(findById(snap, ids.front()), nullptr);
    EXPECT_NE(findById(snap, ids.back()), nullptr);
}

TEST_F(NotificationManagerUnitTest, FadeTimingHoverToPauseAndSuppression) {
    auto& nm = NotificationManager::instance();

    NotificationSpec spec;
    spec.title = "Saved";
    spec.message = "Project saved";
    spec.type = NotificationType::Success;
    spec.durationSeconds = 4.0f; // 4000 ms
    spec.recordInHistory = true;
    const uint64_t id = nm.notify(spec);

    // Fade-in: 75ms of 150ms => alpha 0.5
    nm.advanceTimers(75.0f);
    {
        const auto snap = nm.getNotificationsSnapshot();
        const Notification* n = findById(snap, id);
        ASSERT_NE(n, nullptr);
        EXPECT_NEAR(n->alpha, 0.5f, 1e-3f);
    }

    // Reach steady state
    nm.advanceTimers(200.0f);
    {
        const auto snap = nm.getNotificationsSnapshot();
        const Notification* n = findById(snap, id);
        ASSERT_NE(n, nullptr);
        EXPECT_FLOAT_EQ(n->alpha, 1.0f);
    }

    // Suppressed (Notification Center open): timers must pause completely
    nm.advanceTimers(10000.0f, /*suppressToasts=*/true);
    {
        const auto snap = nm.getNotificationsSnapshot();
        const Notification* n = findById(snap, id);
        ASSERT_NE(n, nullptr);
        EXPECT_TRUE(n->visibleAsToast);
        EXPECT_NEAR(n->elapsedActiveMs, 275.0f, 1e-3f);
    }

    // Advance into fade-out window: elapsed = 3900ms (100ms remaining < 250ms fade-out)
    nm.advanceTimers(3625.0f);
    {
        const auto snap = nm.getNotificationsSnapshot();
        const Notification* n = findById(snap, id);
        ASSERT_NE(n, nullptr);
        EXPECT_TRUE(n->visibleAsToast);
        EXPECT_NEAR(n->alpha, 100.0f / NotificationManager::kFadeOutMs, 1e-3f);
    }

    // Hovering snaps alpha back to 1.0 and pauses timer + guarantees >= 1500ms after unhover
    ASSERT_TRUE(nm.setHovered(id, true));
    nm.advanceTimers(5000.0f);
    {
        const auto snap = nm.getNotificationsSnapshot();
        const Notification* n = findById(snap, id);
        ASSERT_NE(n, nullptr);
        EXPECT_TRUE(n->visibleAsToast);
        EXPECT_FLOAT_EQ(n->alpha, 1.0f);
        EXPECT_LE(n->elapsedActiveMs, 4000.0f - NotificationManager::kMinUnhoverRemainingMs + 1e-3f);
    }

    // Unhover: still visible after 1400ms, expires after another 200ms
    ASSERT_TRUE(nm.setHovered(id, false));
    nm.advanceTimers(1400.0f);
    EXPECT_TRUE(nm.hasActiveNotifications());

    nm.advanceTimers(200.0f);
    EXPECT_FALSE(nm.hasActiveNotifications());
    const auto summary = nm.getSummary();
    EXPECT_EQ(summary.activeToastCount, 0u);
    EXPECT_EQ(summary.historyCount, 1u); // Retained in Notification Center history

    // Ephemeral toast (recordInHistory == false) is completely removed upon expiry
    NotificationSpec ephemeral;
    ephemeral.title = "Ephemeral";
    ephemeral.message = "Gone after expiry";
    ephemeral.durationSeconds = 1.0f;
    ephemeral.recordInHistory = false;
    const uint64_t ephId = nm.notify(ephemeral);
    nm.advanceTimers(1100.0f);
    EXPECT_EQ(findById(nm.getNotificationsSnapshot(), ephId), nullptr);

    // Persistent toast (durationSeconds <= 0) never expires
    const uint64_t persistId = nm.addNotification("Sticky", "Manual dismiss only", NotificationType::Warning, 0.0f);
    nm.advanceTimers(60000.0f);
    const auto snap = nm.getNotificationsSnapshot();
    const Notification* pn = findById(snap, persistId);
    ASSERT_NE(pn, nullptr);
    EXPECT_TRUE(pn->visibleAsToast);
    EXPECT_FLOAT_EQ(pn->alpha, 1.0f);
}

TEST_F(NotificationManagerUnitTest, DismissToastVsDismissAndClearHistory) {
    auto& nm = NotificationManager::instance();

    const uint64_t pid = nm.beginProgress("Indexing", "Working...");
    const uint64_t warnId = nm.addNotification("Warning", "Check ports", NotificationType::Warning);
    const uint64_t errId = nm.addNotification("Error", "Missing pack", NotificationType::Error);

    auto summary = nm.getSummary();
    EXPECT_EQ(summary.unreadCount, 3u);
    EXPECT_TRUE(summary.hasUnreadError);
    EXPECT_TRUE(summary.hasUnreadWarning);

    // Dismissing toast hides floating toast, keeps progress active & history intact
    nm.dismissToast(pid);
    nm.dismissToast(warnId);
    summary = nm.getSummary();
    EXPECT_EQ(summary.activeToastCount, 1u); // Only errId toast still visible
    EXPECT_EQ(summary.activeProgressCount, 1u);
    EXPECT_EQ(summary.historyCount, 2u);
    EXPECT_TRUE(nm.hasActiveNotifications()); // Active progress + errId toast

    // markAllRead clears unread counters and warning/error flags
    nm.markAllRead();
    summary = nm.getSummary();
    EXPECT_EQ(summary.unreadCount, 0u);
    EXPECT_FALSE(summary.hasUnreadError);
    EXPECT_FALSE(summary.hasUnreadWarning);

    // dismiss removes a single entry completely
    nm.dismiss(errId);
    EXPECT_EQ(findById(nm.getNotificationsSnapshot(), errId), nullptr);

    // clearHistory removes remaining non-Progress history while preserving active Progress
    nm.clearHistory();
    summary = nm.getSummary();
    EXPECT_EQ(summary.historyCount, 0u);
    EXPECT_EQ(summary.activeProgressCount, 1u);
    EXPECT_NE(findById(nm.getNotificationsSnapshot(), pid), nullptr);
}

TEST_F(NotificationManagerUnitTest, ActionDispatchRunsOutsideLockAndSupportsReentrancy) {
    auto& nm = NotificationManager::instance();
    bool nestedPosted = false;

    NotificationSpec spec;
    spec.title = "Action Test";
    spec.message = "Click to run nested notify";
    spec.type = NotificationType::Warning;
    spec.actions.push_back(NotificationAction{
        "Run",
        [&]() {
            // Re-entrant call into NotificationManager would deadlock if m_mutex were held!
            nm.addNotification("Follow-up", "Triggered from action", NotificationType::Info);
            nestedPosted = true;
        },
        /*dismissOnClick=*/true,
        /*primary=*/true
    });
    const uint64_t id = nm.notify(std::move(spec));

    EXPECT_TRUE(nm.triggerAction(id, 0));
    EXPECT_TRUE(nestedPosted);

    const auto snap = nm.getNotificationsSnapshot();
    const Notification* orig = findById(snap, id);
    ASSERT_NE(orig, nullptr);
    EXPECT_FALSE(orig->visibleAsToast); // dismissOnClick hid toast
    EXPECT_EQ(snap.size(), 2u);
}

TEST_F(NotificationManagerUnitTest, WakeupCallbackInvokedOutsideLock) {
    auto& nm = NotificationManager::instance();
    std::atomic<int> wakeups{0};

    nm.setWakeupCallback([&]() {
        // Re-entrant read inside wakeup callback verifies m_mutex is NOT held
        (void)nm.getSummary();
        wakeups.fetch_add(1, std::memory_order_relaxed);
    });

    const uint64_t pid = nm.beginProgress("Load", "Starting...");
    EXPECT_GE(wakeups.load(), 1);
    const int afterBegin = wakeups.load();

    EXPECT_TRUE(nm.updateProgress(pid, 0.5f, "Halfway..."));
    EXPECT_GT(wakeups.load(), afterBegin);
    const int afterUpdate = wakeups.load();

    EXPECT_TRUE(nm.completeProgress(pid, "Loaded", "Done"));
    EXPECT_GT(wakeups.load(), afterUpdate);
    const int afterComplete = wakeups.load();

    nm.markAllRead();
    EXPECT_GT(wakeups.load(), afterComplete);
    const int afterRead = wakeups.load();

    nm.clearHistory();
    EXPECT_GT(wakeups.load(), afterRead);
}

TEST_F(NotificationManagerUnitTest, FormatRelativeTime) {
    using namespace std::chrono;
    EXPECT_EQ(NotificationManager::formatRelativeTime(seconds(0)), "just now");
    EXPECT_EQ(NotificationManager::formatRelativeTime(seconds(44)), "just now");
    EXPECT_EQ(NotificationManager::formatRelativeTime(seconds(45)), "1m ago");
    EXPECT_EQ(NotificationManager::formatRelativeTime(minutes(12)), "12m ago");
    EXPECT_EQ(NotificationManager::formatRelativeTime(hours(2)), "2h ago");
    EXPECT_EQ(NotificationManager::formatRelativeTime(hours(72)), "3d ago");
}

TEST_F(NotificationManagerUnitTest, ThreadSafetyStressTest) {
    auto& nm = NotificationManager::instance();
    std::atomic<int> wakeups{0};
    nm.setWakeupCallback([&]() {
        wakeups.fetch_add(1, std::memory_order_relaxed);
    });

    constexpr int kNumThreads = 8;
    constexpr int kOpsPerThread = 120;
    std::vector<std::thread> threads;
    threads.reserve(kNumThreads);

    for (int t = 0; t < kNumThreads; ++t) {
        threads.emplace_back([&, t]() {
            const uint64_t pid = nm.beginProgress(
                "Worker " + std::to_string(t),
                "Starting",
                "worker_prog_" + std::to_string(t));
            for (int i = 0; i < kOpsPerThread; ++i) {
                nm.updateProgress(pid, static_cast<float>(i) / static_cast<float>(kOpsPerThread),
                                  "Step " + std::to_string(i));

                NotificationSpec spec;
                spec.title = "Thread " + std::to_string(t);
                spec.message = "Msg " + std::to_string(i);
                spec.type = (i % 4 == 0) ? NotificationType::Warning : NotificationType::Info;
                if (i % 3 == 0) {
                    spec.tag = "shared_tag_" + std::to_string(i % 5);
                }
                const uint64_t id = nm.notify(std::move(spec));

                if (i % 5 == 0) {
                    nm.dismissToast(id);
                }
                if (i % 7 == 0) {
                    (void)nm.getSummary();
                    (void)nm.getNotificationsSnapshot();
                }
                if (i % 11 == 0) {
                    nm.advanceTimers(16.0f);
                }
                if (i % 19 == 0) {
                    nm.markAllRead();
                }
            }
            nm.completeProgress(pid, "Worker " + std::to_string(t) + " Done", "Complete",
                                NotificationType::Success, 2.0f);
        });
    }

    for (auto& th : threads) {
        th.join();
    }

    const auto summary = nm.getSummary();
    EXPECT_EQ(summary.activeProgressCount, 0u);
    EXPECT_LE(summary.historyCount, NotificationManager::kMaxHistoryEntries);
    EXPECT_GT(wakeups.load(), kNumThreads * kOpsPerThread);
}

TEST_F(NotificationManagerUnitTest, ToastOnlyNotificationsExcludedFromHistoryAndUnread) {
    auto& nm = NotificationManager::instance();

    const uint64_t toastId = nm.addToast("Project Saved", "Saved cleanly", NotificationType::Info, 1.0f);
    {
        const auto summary = nm.getSummary();
        EXPECT_EQ(summary.activeToastCount, 1u);
        EXPECT_EQ(summary.historyCount, 0u);
        EXPECT_EQ(summary.unreadCount, 0u);
        EXPECT_TRUE(nm.hasActiveNotifications());
    }

    // Expires completely without entering history
    nm.advanceTimers(1100.0f);
    EXPECT_EQ(findById(nm.getNotificationsSnapshot(), toastId), nullptr);
    EXPECT_EQ(nm.getSummary().historyCount, 0u);

    // Progress completed with recordInHistory = false lingers as toast then vanishes cleanly
    const uint64_t pid = nm.beginProgress("Loading Project", "Reading...");
    EXPECT_EQ(nm.getSummary().activeProgressCount, 1u);
    EXPECT_EQ(nm.getSummary().unreadCount, 1u);

    EXPECT_TRUE(nm.completeProgress(pid, "Project Loaded", "Ready.", NotificationType::Success, 1.0f, false));
    {
        const auto summary = nm.getSummary();
        EXPECT_EQ(summary.activeProgressCount, 0u);
        EXPECT_EQ(summary.activeToastCount, 1u);
        EXPECT_EQ(summary.historyCount, 0u);
        EXPECT_EQ(summary.unreadCount, 0u);
    }

    nm.advanceTimers(1100.0f);
    EXPECT_EQ(findById(nm.getNotificationsSnapshot(), pid), nullptr);
    EXPECT_EQ(nm.getSummary().historyCount, 0u);
    EXPECT_FALSE(nm.hasActiveNotifications());
}
