#include "services/GameDataCache.h"

#include "common/FilesystemUtils.h"

#include <absl/log/log.h>

#include <algorithm>
#include <chrono>

namespace {

std::filesystem::path resolveManifestPath(const std::filesystem::path& manifestOrDir) {
    std::error_code ec;
    if (std::filesystem::is_directory(manifestOrDir, ec) && !ec) {
        return manifestOrDir / "game.json";
    }
    return manifestOrDir;
}

std::string formatLoadReportErrors(const gamedata::LoadReport& report, const std::filesystem::path& path) {
    if (!report.errors.empty()) {
        std::string out;
        for (size_t i = 0; i < report.errors.size(); ++i) {
            if (i > 0) out += "\n";
            out += report.errors[i].formatted;
        }
        return out;
    }
    return "Failed to load game data from: " + pathToUtf8(path);
}

void hashCombine(size_t& seed, size_t v) noexcept {
    seed ^= v + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
}

} // namespace

size_t GameDataCache::CacheKeyHash::operator()(const CacheKey& k) const noexcept {
    size_t seed = std::hash<std::string>{}(k.canonical_path);
    hashCombine(seed, std::hash<int64_t>{}(k.mtime_ticks));
    hashCombine(seed, std::hash<uint64_t>{}(k.file_size));
    hashCombine(seed, std::hash<uint64_t>{}(k.epoch));
    hashCombine(seed, std::hash<bool>{}(k.ignore_errors));
    return seed;
}

GameDataCache& GameDataCache::instance() {
    static GameDataCache s_instance;
    return s_instance;
}

GameDataCache::~GameDataCache() {
    std::vector<WorkerHandle> workersToJoin;
    std::vector<std::shared_ptr<InFlightEntry>> inFlightToWake;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& w : m_workers) {
            if (w.cancel_flag) {
                w.cancel_flag->store(true, std::memory_order_relaxed);
            }
        }
        for (auto& [_, entry] : m_inFlight) {
            inFlightToWake.push_back(entry);
        }
        workersToJoin = std::move(m_workers);
        m_workers.clear();
    }

    for (auto& entry : inFlightToWake) {
        if (entry) {
            entry->cv.notify_all();
        }
    }

    for (auto& w : workersToJoin) {
        if (w.thread.joinable()) {
            w.thread.join();
        }
    }
}

void GameDataCache::reapFinishedWorkers() {
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_workers.begin();
        while (it != m_workers.end()) {
            if (it->finished && it->finished->load(std::memory_order_acquire)) {
                if (it->thread.joinable()) {
                    toJoin.push_back(std::move(it->thread));
                }
                it = m_workers.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& t : toJoin) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void GameDataCache::invalidateAll() {
    std::lock_guard<std::mutex> lock(m_mutex);
    ++m_cacheEpoch;
    m_stats.epoch = m_cacheEpoch;
    m_resident.clear();
}

void GameDataCache::notifyCancellation() {
    std::vector<std::shared_ptr<InFlightEntry>> entries;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        entries.reserve(m_inFlight.size());
        for (const auto& [_, entry] : m_inFlight) {
            entries.push_back(entry);
        }
    }
    for (auto& entry : entries) {
        if (entry) {
            entry->cv.notify_all();
        }
    }
}

uint64_t GameDataCache::epoch() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_cacheEpoch;
}

size_t GameDataCache::residentCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    size_t count = 0;
    for (const auto& [_, weak] : m_resident) {
        if (!weak.expired()) {
            ++count;
        }
    }
    return count;
}

GameDataCacheStats GameDataCache::stats() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    GameDataCacheStats out = m_stats;
    out.epoch = m_cacheEpoch;
    return out;
}

void GameDataCache::resetStats() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_stats = GameDataCacheStats{};
    m_stats.epoch = m_cacheEpoch;
}

void GameDataCache::setPreLoadHookForTesting(
    std::function<void(const std::filesystem::path&, const std::atomic<bool>*)> hook) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_preLoadHook = std::move(hook);
}

PackAcquireResult GameDataCache::acquire(
    const std::filesystem::path& manifestOrDir,
    const std::atomic<bool>* cancelFlag,
    std::function<void(const gamedata::LoadProgress&)> progressCb,
    bool ignoreErrors) {
    reapFinishedWorkers();

    PackAcquireResult result;
    if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_relaxed)) {
        result.cancelled = true;
        return result;
    }

    const std::filesystem::path manifestPath = resolveManifestPath(manifestOrDir);
    std::error_code ec;
    const bool exists = std::filesystem::exists(manifestPath, ec) && !ec &&
                        std::filesystem::is_regular_file(manifestPath, ec) && !ec;
    if (!exists) {
        gamedata::GamePackage dummyPkg;
        gamedata::LoadOptions opts;
        opts.ignore_errors = ignoreErrors;
        opts.cancel_flag = cancelFlag;
        gamedata::loadGamePackage(manifestPath, dummyPkg, result.load_report, opts);
        result.cancelled = result.load_report.cancelled;
        result.error = result.cancelled
            ? std::string{}
            : formatLoadReportErrors(result.load_report, manifestPath);
        return result;
    }

    std::filesystem::path canonicalPath = std::filesystem::weakly_canonical(manifestPath, ec);
    if (ec || canonicalPath.empty()) {
        canonicalPath = manifestPath.lexically_normal();
    }

    std::error_code mtimeEc;
    const auto mtime = std::filesystem::last_write_time(manifestPath, mtimeEc);
    const int64_t mtimeTicks = mtimeEc ? 0 : static_cast<int64_t>(mtime.time_since_epoch().count());

    std::error_code sizeEc;
    const uint64_t fileSize = std::filesystem::file_size(manifestPath, sizeEc);
    const uint64_t resolvedSize = sizeEc ? 0 : fileSize;

    std::shared_ptr<InFlightEntry> entry;
    uint64_t myWaiterId = 0;
    bool hasInitialProgress = false;
    gamedata::LoadProgress initialProgress;
    bool joinedExisting = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        // Opportunistically prune expired weak_ptrs so the map stays small.
        for (auto it = m_resident.begin(); it != m_resident.end();) {
            if (it->second.expired()) {
                it = m_resident.erase(it);
            } else {
                ++it;
            }
        }

        CacheKey key;
        key.canonical_path = pathToUtf8(canonicalPath);
        key.mtime_ticks = mtimeTicks;
        key.file_size = resolvedSize;
        key.epoch = m_cacheEpoch;
        key.ignore_errors = ignoreErrors;

        // 1. Check resident weak_ptr cache first.
        if (auto resIt = m_resident.find(key); resIt != m_resident.end()) {
            if (auto locked = resIt->second.lock()) {
                ++m_stats.cache_hits;
                result.ok = true;
                result.from_cache = true;
                result.pack = std::move(locked);
                result.load_report = result.pack->load_report;
                // Report completion progress outside lock below.
            } else {
                m_resident.erase(resIt);
            }
        }

        if (!result.ok) {
            // 2. Single-flight in-flight lookup or creation (lock hierarchy: m_mutex -> entry->mutex).
            auto inflightIt = m_inFlight.find(key);
            bool canJoinExisting = false;
            if (inflightIt != m_inFlight.end() && inflightIt->second) {
                std::lock_guard<std::mutex> entryLock(inflightIt->second->mutex);
                const bool aborting =
                    inflightIt->second->done ||
                    inflightIt->second->active_waiters == 0 ||
                    inflightIt->second->loader_cancel_flag->load(std::memory_order_relaxed);
                if (!aborting) {
                    entry = inflightIt->second;
                    canJoinExisting = true;
                    joinedExisting = true;
                    ++m_stats.in_flight_joins;
                    ++entry->active_waiters;
                    if (progressCb) {
                        myWaiterId = entry->next_waiter_id++;
                        entry->progress_waiters.push_back(WaiterProgressSlot{myWaiterId, progressCb});
                    }
                    if (entry->has_progress) {
                        hasInitialProgress = true;
                        initialProgress = entry->latest_progress;
                    }
                }
            }

            if (!canJoinExisting) {
                entry = std::make_shared<InFlightEntry>();
                {
                    std::lock_guard<std::mutex> entryLock(entry->mutex);
                    entry->active_waiters = 1;
                    if (progressCb) {
                        myWaiterId = entry->next_waiter_id++;
                        entry->progress_waiters.push_back(WaiterProgressSlot{myWaiterId, progressCb});
                    }
                }
                m_inFlight[key] = entry;
                ++m_stats.loads_started;

                auto finishedFlag = std::make_shared<std::atomic<bool>>(false);
                auto hookCopy = m_preLoadHook;
                WorkerHandle handle;
                handle.finished = finishedFlag;
                handle.cancel_flag = entry->loader_cancel_flag;
                handle.thread = std::thread(
                    &GameDataCache::runLoaderJob,
                    this,
                    key,
                    canonicalPath,
                    ignoreErrors,
                    entry,
                    finishedFlag,
                    std::move(hookCopy));
                m_workers.push_back(std::move(handle));
            }
        }
    }

    if (result.ok) {
        if (progressCb) {
            progressCb(gamedata::LoadProgress{"Loaded from cache", 1.0f});
        }
        return result;
    }

    // Deliver latest in-flight progress snapshot to late waiters outside all locks.
    if (hasInitialProgress && progressCb) {
        progressCb(initialProgress);
    }

    // 3. Wait for completion or per-waiter cancellation.
    {
        std::unique_lock<std::mutex> entryLock(entry->mutex);
        auto removeMyProgressSlot = [&]() {
            if (myWaiterId == 0) return;
            auto& slots = entry->progress_waiters;
            slots.erase(
                std::remove_if(slots.begin(), slots.end(),
                               [&](const WaiterProgressSlot& s) { return s.waiter_id == myWaiterId; }),
                slots.end());
            myWaiterId = 0;
        };

        while (!entry->done) {
            if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_relaxed)) {
                removeMyProgressSlot();
                if (entry->active_waiters > 0) {
                    --entry->active_waiters;
                }
                if (entry->active_waiters == 0) {
                    entry->loader_cancel_flag->store(true, std::memory_order_relaxed);
                }
                result.ok = false;
                result.cancelled = true;
                result.joined_in_flight = joinedExisting;
                return result;
            }

            if (cancelFlag != nullptr) {
                entry->cv.wait_for(entryLock, std::chrono::milliseconds(15));
            } else {
                entry->cv.wait(entryLock);
            }
        }

        // Loader finished.
        removeMyProgressSlot();
        result.joined_in_flight = joinedExisting;
        result.cancelled = entry->cancelled;
        result.error = entry->error;
        result.load_report = entry->load_report;
        if (!entry->cancelled && entry->result != nullptr) {
            result.ok = true;
            result.pack = entry->result;
        }

        if (entry->active_waiters > 0) {
            --entry->active_waiters;
        }
        // Release the entry's shared_ptr immediately once the last waiter has copied it so
        // callers own the sole strong references and weak_ptr expiration is deterministic.
        if (entry->active_waiters == 0) {
            entry->result.reset();
        }
    }

    return result;
}

void GameDataCache::runLoaderJob(
    CacheKey key,
    std::filesystem::path canonicalManifestPath,
    bool ignoreErrors,
    std::shared_ptr<InFlightEntry> entry,
    std::shared_ptr<std::atomic<bool>> finishedFlag,
    std::function<void(const std::filesystem::path&, const std::atomic<bool>*)> preLoadHook) {
    auto broadcastProgress = [&](const gamedata::LoadProgress& p) {
        std::vector<std::function<void(const gamedata::LoadProgress&)>> callbacks;
        {
            std::lock_guard<std::mutex> entryLock(entry->mutex);
            entry->has_progress = true;
            entry->latest_progress = p;
            callbacks.reserve(entry->progress_waiters.size());
            for (const auto& slot : entry->progress_waiters) {
                if (slot.cb) {
                    callbacks.push_back(slot.cb);
                }
            }
        }
        for (const auto& cb : callbacks) {
            cb(p);
        }
    };

    if (preLoadHook) {
        preLoadHook(canonicalManifestPath, entry->loader_cancel_flag.get());
    }

    auto loadedData = std::make_shared<GameData>();
    gamedata::LoadReport report;
    std::shared_ptr<LoadedPack> loadedPack;
    std::string errorStr;
    bool cancelled = false;

    const auto totalStart = std::chrono::steady_clock::now();

    if (entry->loader_cancel_flag->load(std::memory_order_relaxed)) {
        cancelled = true;
        report.cancelled = true;
    } else {
        gamedata::LoadOptions opts;
        opts.ignore_errors = ignoreErrors;
        opts.cancel_flag = entry->loader_cancel_flag.get();
        opts.progress_cb = [&](const gamedata::LoadProgress& lp) {
            gamedata::LoadProgress weighted;
            weighted.stage = lp.stage;
            weighted.fraction = (lp.fraction >= 0.0f)
                ? std::clamp(lp.fraction * 0.80f, 0.0f, 0.80f)
                : -1.0f;
            broadcastProgress(weighted);
        };

        const bool loadOk = gamedata::loadGamePackage(canonicalManifestPath, *loadedData, report, opts);
        if (report.cancelled || entry->loader_cancel_flag->load(std::memory_order_relaxed)) {
            cancelled = true;
            report.cancelled = true;
        } else if (!loadOk) {
            errorStr = formatLoadReportErrors(report, canonicalManifestPath);
            LOG(ERROR) << "GameDataCache failed to load pack '" << canonicalManifestPath << "': " << errorStr;
        } else {
            gamedata::ensureBuiltInDefaultProfile(*loadedData);

            broadcastProgress(gamedata::LoadProgress{"Building recipe index", 0.80f});
            const auto indexStart = std::chrono::steady_clock::now();
            gamedata::RecipeSearchIndex index = gamedata::RecipeSearchIndex::build(
                *loadedData,
                entry->loader_cancel_flag.get(),
                [&](float f) {
                    const float weightedFrac = 0.80f + 0.20f * std::clamp(f, 0.0f, 1.0f);
                    broadcastProgress(gamedata::LoadProgress{"Building recipe index", weightedFrac});
                });

            if (entry->loader_cancel_flag->load(std::memory_order_relaxed)) {
                cancelled = true;
                report.cancelled = true;
            } else {
                const double indexMs = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - indexStart).count();
                const double totalMs = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - totalStart).count();
                LOG(INFO) << "GameDataCache loaded '" << canonicalManifestPath
                          << "' (" << index.recipeCount() << " recipes; index " << indexMs
                          << " ms, total " << totalMs << " ms).";

                loadedPack = std::make_shared<LoadedPack>();
                loadedPack->canonical_manifest_path = canonicalManifestPath;
                loadedPack->game_data = std::move(loadedData);
                loadedPack->recipe_search_index =
                    std::make_shared<const gamedata::RecipeSearchIndex>(std::move(index));
                loadedPack->load_report = report;

                broadcastProgress(gamedata::LoadProgress{"Package ready", 1.0f});
            }
        }
    }

    // Atomically transition from m_inFlight -> m_resident (lock order: m_mutex -> entry->mutex).
    {
        std::lock_guard<std::mutex> cacheLock(m_mutex);
        auto it = m_inFlight.find(key);
        if (it != m_inFlight.end() && it->second == entry) {
            m_inFlight.erase(it);
        }

        if (cancelled) {
            ++m_stats.loads_cancelled;
        } else if (loadedPack != nullptr) {
            ++m_stats.loads_completed;
        }

        std::lock_guard<std::mutex> entryLock(entry->mutex);
        entry->cancelled = cancelled;
        entry->error = std::move(errorStr);
        entry->load_report = std::move(report);
        if (!cancelled && loadedPack != nullptr && entry->active_waiters > 0) {
            if (key.epoch == m_cacheEpoch) {
                m_resident[key] = std::weak_ptr<const LoadedPack>(loadedPack);
            }
            entry->result = std::move(loadedPack);
        } else {
            loadedPack.reset();
        }
        entry->done = true;
    }

    entry->cv.notify_all();
    // Drop entry before marking finished so no local reference outlives completion unnecessarily.
    entry.reset();
    finishedFlag->store(true, std::memory_order_release);
}
