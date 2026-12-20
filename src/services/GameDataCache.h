#ifndef GAMEDATACACHE_H
#define GAMEDATACACHE_H

#include "core/data/GameData.h"
#include "core/data/GameDataLoader.h"
#include "core/data/RecipeSearchIndex.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct LoadedPack {
    std::filesystem::path canonical_manifest_path;
    std::shared_ptr<const GameData> game_data;
    std::shared_ptr<const gamedata::RecipeSearchIndex> recipe_search_index;
    gamedata::LoadReport load_report;
};

struct PackAcquireResult {
    bool ok = false;
    bool cancelled = false;
    bool from_cache = false;
    bool joined_in_flight = false;
    std::string error;
    std::shared_ptr<const LoadedPack> pack;
    gamedata::LoadReport load_report;
};

struct GameDataCacheStats {
    uint64_t cache_hits = 0;
    uint64_t in_flight_joins = 0;
    uint64_t loads_started = 0;
    uint64_t loads_completed = 0;
    uint64_t loads_cancelled = 0;
    uint64_t epoch = 0;
};

// Thread-safe shared cache of loaded GameData v4 packages + prebuilt RecipeSearchIndex.
//
// Invariants (notifications-and-async-load.md §3.2):
// - Resident entries are stored as std::weak_ptr<const LoadedPack> so memory is reclaimed
//   immediately when the last referencing tab / preview drops its shared_ptr.
// - Cache key is (canonical_manifest_path, manifest_mtime, manifest_size, cache_epoch, ignore_errors).
// - Concurrent callers requesting the same key attach to a single in-flight loader job
//   (single-flight deduplication).
// - Multi-waiter cancellation: cancelling one waiter lets that waiter exit immediately while
//   keeping the underlying pack load running for remaining waiters; only when all waiters
//   cancel does the underlying loader cancel flag fire.
class GameDataCache {
public:
    static GameDataCache& instance();

    GameDataCache() = default;
    ~GameDataCache();

    GameDataCache(const GameDataCache&) = delete;
    GameDataCache& operator=(const GameDataCache&) = delete;

    // Acquires a LoadedPack for `manifestOrDir` (package directory or direct game.json path).
    // Thread-safe; may block while waiting on disk load or an in-flight load for the same key.
    PackAcquireResult acquire(
        const std::filesystem::path& manifestOrDir,
        const std::atomic<bool>* cancelFlag = nullptr,
        std::function<void(const gamedata::LoadProgress&)> progressCb = nullptr,
        bool ignoreErrors = false);

    // Bumps the cache epoch and clears resident weak_ptr entries. Existing holders keep their
    // std::shared_ptr<const LoadedPack> safely; subsequent acquires reload fresh data from disk.
    void invalidateAll();

    // Wakes waiting acquire() calls immediately so a newly set cancelFlag is observed without
    // waiting for the polling wakeup interval.
    void notifyCancellation();

    uint64_t epoch() const;
    size_t residentCount() const;
    GameDataCacheStats stats() const;
    void resetStats();

    // Test-only synchronization hook invoked on the loader thread immediately before loading.
    void setPreLoadHookForTesting(
        std::function<void(const std::filesystem::path&, const std::atomic<bool>*)> hook);

private:
    struct CacheKey {
        std::string canonical_path;
        int64_t mtime_ticks = 0;
        uint64_t file_size = 0;
        uint64_t epoch = 0;
        bool ignore_errors = false;

        bool operator==(const CacheKey&) const = default;
    };

    struct CacheKeyHash {
        size_t operator()(const CacheKey& k) const noexcept;
    };

    struct WaiterProgressSlot {
        uint64_t waiter_id = 0;
        std::function<void(const gamedata::LoadProgress&)> cb;
    };

    struct InFlightEntry {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        bool cancelled = false;
        std::shared_ptr<const LoadedPack> result;
        std::string error;
        gamedata::LoadReport load_report;

        bool has_progress = false;
        gamedata::LoadProgress latest_progress;
        uint64_t next_waiter_id = 1;
        std::vector<WaiterProgressSlot> progress_waiters;

        size_t active_waiters = 0;
        std::shared_ptr<std::atomic<bool>> loader_cancel_flag =
            std::make_shared<std::atomic<bool>>(false);
    };

    struct WorkerHandle {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> finished;
        std::shared_ptr<std::atomic<bool>> cancel_flag;
    };

    void runLoaderJob(
        CacheKey key,
        std::filesystem::path canonicalManifestPath,
        bool ignoreErrors,
        std::shared_ptr<InFlightEntry> entry,
        std::shared_ptr<std::atomic<bool>> finishedFlag,
        std::function<void(const std::filesystem::path&, const std::atomic<bool>*)> preLoadHook);

    void reapFinishedWorkers();

    mutable std::mutex m_mutex;
    uint64_t m_cacheEpoch = 1;
    std::unordered_map<CacheKey, std::weak_ptr<const LoadedPack>, CacheKeyHash> m_resident;
    std::unordered_map<CacheKey, std::shared_ptr<InFlightEntry>, CacheKeyHash> m_inFlight;
    std::vector<WorkerHandle> m_workers;
    GameDataCacheStats m_stats;
    std::function<void(const std::filesystem::path&, const std::atomic<bool>*)> m_preLoadHook;
};

#endif // GAMEDATACACHE_H
