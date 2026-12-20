#include <gtest/gtest.h>

#include "core/data/GameDataLoader.h"
#include "core/data/RecipeSearchIndex.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "services/GameDataCache.h"
#include "services/NotificationManager.h"
#include "services/ProjectIo.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

class TempPackDir {
public:
    explicit TempPackDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        m_dir = fs::temp_directory_path() / ("fp_test_gdcache_" + tag + "_" + std::to_string(stamp));
        fs::create_directories(m_dir);
    }

    ~TempPackDir() {
        std::error_code ec;
        fs::remove_all(m_dir, ec);
    }

    const fs::path& path() const { return m_dir; }

    fs::path writeFile(const fs::path& relPath, const std::string& content) const {
        const fs::path full = m_dir / relPath;
        fs::create_directories(full.parent_path());
        std::ofstream ofs(full, std::ios::binary);
        ofs << content;
        ofs.close();
        return full;
    }

private:
    fs::path m_dir;
};

// Generates a multi-shard synthetic GameData v4 package on disk with `numShards` recipe shards
// totaling `numShards * recipesPerShard` recipes.
fs::path writeSyntheticShardedPack(
    const TempPackDir& dir,
    const std::string& gameId,
    const std::string& dataVersion,
    const std::string& gameName,
    int numShards,
    int recipesPerShard) {
    std::string manifest = "{\n";
    manifest += "  \"schema_version\": 4,\n";
    manifest += "  \"game\": { \"id\": \"" + gameId + "\", \"name\": \"" + gameName +
                "\", \"data_version\": \"" + dataVersion + "\" },\n";
    manifest += "  \"units\": { \"recipe_time\": \"s\", \"default_rate\": \"min\" },\n";
    manifest += "  \"resources\": [\n";
    manifest += "    { \"id\": \"iron_ore\", \"name\": \"Iron Ore\", \"kind\": \"item\" },\n";
    manifest += "    { \"id\": \"iron_ingot\", \"name\": \"Iron Ingot\", \"kind\": \"item\" },\n";
    manifest += "    { \"id\": \"iron_plate\", \"name\": \"Iron Plate\", \"kind\": \"item\" }\n";
    manifest += "  ],\n";
    manifest += "  \"machines\": [\n";
    manifest += "    { \"id\": \"smelter\", \"name\": \"Smelter\", \"speed\": 1.0 },\n";
    manifest += "    { \"id\": \"constructor\", \"name\": \"Constructor\", \"speed\": 1.0 }\n";
    manifest += "  ],\n";
    manifest += "  \"include\": [";
    for (int s = 0; s < numShards; ++s) {
        if (s > 0) manifest += ", ";
        manifest += "\"shards/recipes_" + std::to_string(s) + ".json\"";
    }
    manifest += "]\n";
    manifest += "}\n";

    fs::path manifestPath = dir.writeFile("game.json", manifest);

    for (int s = 0; s < numShards; ++s) {
        std::string shard = "{ \"recipes\": [\n";
        for (int r = 0; r < recipesPerShard; ++r) {
            const int idx = s * recipesPerShard + r;
            if (r > 0) shard += ",\n";
            shard += "  { \"id\": \"rec_" + std::to_string(idx) +
                     "\", \"name\": \"Recipe " + std::to_string(idx) +
                     "\", \"time\": 2.0, \"machines\": [\"smelter\"], "
                     "\"in\": [[\"iron_ore\", 1]], \"out\": [[\"iron_ingot\", 1]] }";
        }
        shard += "\n] }\n";
        dir.writeFile("shards/recipes_" + std::to_string(s) + ".json", shard);
    }

    return manifestPath;
}

fs::path satisfactoryFixturePath() {
    return fs::path(FP_TEST_DATA_DIR) / "satisfactory" / "game.json";
}

} // namespace

// ============================================================================
// 1. GameDataLoader Progress & Cancellation Tests
// ============================================================================

TEST(GameDataLoaderProgressTest, ReportsMonotonicProgressAcrossStages) {
    TempPackDir dir("progress");
    const fs::path manifest = writeSyntheticShardedPack(dir, "synth_game", "1.0", "Synth", 4, 1500);

    std::vector<gamedata::LoadProgress> events;
    gamedata::LoadOptions opts;
    opts.progress_cb = [&](const gamedata::LoadProgress& p) {
        events.push_back(p);
    };

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackage(manifest, pkg, report, opts));
    EXPECT_FALSE(report.cancelled);
    EXPECT_TRUE(report.ok());
    EXPECT_EQ(pkg.recipes.size(), 6000u);

    ASSERT_GE(events.size(), 6u);
    float prevFrac = -1.0f;
    bool sawShards = false;
    bool sawRecipes = false;
    for (const auto& ev : events) {
        EXPECT_GE(ev.fraction, 0.0f);
        EXPECT_LE(ev.fraction, 1.0f);
        EXPECT_GE(ev.fraction, prevFrac);
        prevFrac = ev.fraction;
        if (ev.stage.find("Parsing shards") != std::string::npos) {
            sawShards = true;
        }
        if (ev.stage.find("Validating recipes") != std::string::npos) {
            sawRecipes = true;
        }
    }
    EXPECT_TRUE(sawShards);
    EXPECT_TRUE(sawRecipes);
    EXPECT_FLOAT_EQ(events.back().fraction, 1.0f);
}

TEST(GameDataLoaderProgressTest, CancelBeforeStartReturnsCancelledWithoutFatalError) {
    std::atomic<bool> cancel{true};
    gamedata::LoadOptions opts;
    opts.cancel_flag = &cancel;

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    EXPECT_FALSE(gamedata::loadGamePackage(satisfactoryFixturePath(), pkg, report, opts));
    EXPECT_TRUE(report.cancelled);
    EXPECT_FALSE(report.fatal);
    EXPECT_FALSE(report.ok());
    EXPECT_TRUE(pkg.recipes.empty());
}

TEST(GameDataLoaderProgressTest, CancelDuringStage0ShardsStopsEarly) {
    TempPackDir dir("cancel_stage0");
    const fs::path manifest = writeSyntheticShardedPack(dir, "synth_game", "1.0", "Synth", 6, 50);

    std::atomic<bool> cancel{false};
    int shardEventsSeen = 0;
    gamedata::LoadOptions opts;
    opts.cancel_flag = &cancel;
    opts.progress_cb = [&](const gamedata::LoadProgress& p) {
        if (p.stage.find("Parsing shards") != std::string::npos) {
            ++shardEventsSeen;
            if (shardEventsSeen == 2) {
                cancel.store(true, std::memory_order_relaxed);
            }
        }
    };

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    EXPECT_FALSE(gamedata::loadGamePackage(manifest, pkg, report, opts));
    EXPECT_TRUE(report.cancelled);
    EXPECT_FALSE(report.ok());
    EXPECT_TRUE(pkg.recipes.empty());
    EXPECT_EQ(shardEventsSeen, 2);
}

TEST(GameDataLoaderProgressTest, CancelDuringStage8RecipesStopsEarly) {
    TempPackDir dir("cancel_stage8");
    const fs::path manifest = writeSyntheticShardedPack(dir, "synth_game", "1.0", "Synth", 2, 3000);

    std::atomic<bool> cancel{false};
    int recipeEventsSeen = 0;
    gamedata::LoadOptions opts;
    opts.cancel_flag = &cancel;
    opts.progress_cb = [&](const gamedata::LoadProgress& p) {
        if (p.stage.find("Validating recipes") != std::string::npos) {
            ++recipeEventsSeen;
            if (recipeEventsSeen == 2) {
                cancel.store(true, std::memory_order_relaxed);
            }
        }
    };

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    EXPECT_FALSE(gamedata::loadGamePackage(manifest, pkg, report, opts));
    EXPECT_TRUE(report.cancelled);
    EXPECT_FALSE(report.ok());
    EXPECT_TRUE(pkg.recipes.empty());
    EXPECT_EQ(recipeEventsSeen, 2);
}

// ============================================================================
// 2. RecipeSearchIndex::build Progress & Cancellation Tests
// ============================================================================

TEST(RecipeSearchIndexProgressTest, ReportsProgressAndSupportsCancellation) {
    TempPackDir dir("idx_progress");
    const fs::path manifest = writeSyntheticShardedPack(dir, "synth_game", "1.0", "Synth", 2, 2500);

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackage(manifest, pkg, report));
    ASSERT_EQ(pkg.recipes.size(), 5000u);

    // Full build with progress callback
    std::vector<float> fractions;
    auto fullIdx = gamedata::RecipeSearchIndex::build(
        pkg, nullptr, [&](float f) { fractions.push_back(f); });
    EXPECT_EQ(fullIdx.recipeCount(), 5000u);
    ASSERT_GE(fractions.size(), 3u);
    for (size_t i = 1; i < fractions.size(); ++i) {
        EXPECT_GE(fractions[i], fractions[i - 1]);
    }
    EXPECT_FLOAT_EQ(fractions.back(), 1.0f);

    // Cancelled mid-build
    std::atomic<bool> cancel{false};
    int progressCalls = 0;
    auto cancelledIdx = gamedata::RecipeSearchIndex::build(
        pkg, &cancel, [&](float) {
            ++progressCalls;
            if (progressCalls == 2) {
                cancel.store(true, std::memory_order_relaxed);
            }
        });
    EXPECT_EQ(cancelledIdx.recipeCount(), 0u);
    EXPECT_EQ(progressCalls, 2);
}

// ============================================================================
// 3. GameDataCache Tests (weak_ptr, Single-Flight, Cancellation, Epoch, Mtime)
// ============================================================================

TEST(GameDataCacheTest, CacheHitAndImmediateWeakPtrRelease) {
    GameDataCache cache;
    const fs::path manifest = satisfactoryFixturePath();

    // Cold miss
    auto res1 = cache.acquire(manifest);
    ASSERT_TRUE(res1.ok) << res1.error;
    EXPECT_FALSE(res1.from_cache);
    EXPECT_FALSE(res1.joined_in_flight);
    ASSERT_NE(res1.pack, nullptr);
    ASSERT_NE(res1.pack->game_data, nullptr);
    ASSERT_NE(res1.pack->recipe_search_index, nullptr);
    EXPECT_EQ(res1.pack->recipe_search_index->recipeCount(), res1.pack->game_data->recipes.size());
    EXPECT_EQ(cache.residentCount(), 1u);

    // Warm hit while res1.pack is alive
    auto res2 = cache.acquire(manifest);
    ASSERT_TRUE(res2.ok);
    EXPECT_TRUE(res2.from_cache);
    EXPECT_EQ(res2.pack.get(), res1.pack.get());
    EXPECT_EQ(res2.pack->recipe_search_index.get(), res1.pack->recipe_search_index.get());

    auto st = cache.stats();
    EXPECT_EQ(st.loads_started, 1u);
    EXPECT_EQ(st.cache_hits, 1u);

    // Drop all caller references -> weak_ptr must expire immediately with zero sleep
    res1.pack.reset();
    res2.pack.reset();
    EXPECT_EQ(cache.residentCount(), 0u);

    // Subsequent acquire reloads from disk
    auto res3 = cache.acquire(manifest);
    ASSERT_TRUE(res3.ok);
    EXPECT_FALSE(res3.from_cache);
    EXPECT_EQ(cache.stats().loads_started, 2u);
}

TEST(GameDataCacheTest, ConcurrentSingleFlightDeduplicatesLoads) {
    GameDataCache cache;
    const fs::path manifest = satisfactoryFixturePath();

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool loaderEntered = false;
    bool allowLoaderProceed = false;

    cache.setPreLoadHookForTesting([&](const fs::path&, const std::atomic<bool>*) {
        std::unique_lock<std::mutex> lk(gateMutex);
        loaderEntered = true;
        gateCv.notify_all();
        gateCv.wait(lk, [&]() { return allowLoaderProceed; });
    });

    constexpr int kCallers = 4;
    std::vector<std::future<PackAcquireResult>> futures;
    futures.reserve(kCallers);
    for (int i = 0; i < kCallers; ++i) {
        futures.push_back(std::async(std::launch::async, [&]() {
            return cache.acquire(manifest);
        }));
    }

    // Wait until loader has started and the remaining (kCallers - 1) callers have joined in-flight.
    {
        std::unique_lock<std::mutex> lk(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lk, std::chrono::seconds(5), [&]() { return loaderEntered; }));
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (cache.stats().in_flight_joins < static_cast<uint64_t>(kCallers - 1) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    EXPECT_EQ(cache.stats().loads_started, 1u);
    EXPECT_EQ(cache.stats().in_flight_joins, static_cast<uint64_t>(kCallers - 1));

    // Release the loader.
    {
        std::lock_guard<std::mutex> lk(gateMutex);
        allowLoaderProceed = true;
    }
    gateCv.notify_all();

    std::vector<PackAcquireResult> results;
    for (auto& f : futures) {
        results.push_back(f.get());
    }

    const LoadedPack* sharedPtrAddr = results[0].pack.get();
    ASSERT_NE(sharedPtrAddr, nullptr);
    for (const auto& r : results) {
        ASSERT_TRUE(r.ok) << r.error;
        EXPECT_FALSE(r.cancelled);
        EXPECT_EQ(r.pack.get(), sharedPtrAddr);
    }
    const auto finalStats = cache.stats();
    EXPECT_EQ(finalStats.loads_started, 1u);
    EXPECT_EQ(finalStats.loads_completed, 1u);
    EXPECT_EQ(finalStats.in_flight_joins, static_cast<uint64_t>(kCallers - 1));
}

TEST(GameDataCacheTest, PartialWaiterCancelKeepsLoadRunningForOtherWaiter) {
    GameDataCache cache;
    const fs::path manifest = satisfactoryFixturePath();

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool loaderEntered = false;
    bool allowLoaderProceed = false;
    const std::atomic<bool>* observedLoaderCancel = nullptr;

    cache.setPreLoadHookForTesting([&](const fs::path&, const std::atomic<bool>* loaderCancel) {
        std::unique_lock<std::mutex> lk(gateMutex);
        loaderEntered = true;
        observedLoaderCancel = loaderCancel;
        gateCv.notify_all();
        gateCv.wait(lk, [&]() { return allowLoaderProceed; });
    });

    std::atomic<bool> cancelA{false};
    std::atomic<bool> cancelB{false};

    auto futA = std::async(std::launch::async, [&]() {
        return cache.acquire(manifest, &cancelA);
    });
    auto futB = std::async(std::launch::async, [&]() {
        return cache.acquire(manifest, &cancelB);
    });

    {
        std::unique_lock<std::mutex> lk(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lk, std::chrono::seconds(5), [&]() { return loaderEntered; }));
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (cache.stats().in_flight_joins < 1 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    ASSERT_EQ(cache.stats().in_flight_joins, 1u);

    // Cancel Waiter A only; A must exit promptly while loaderCancel stays false for Waiter B.
    cancelA.store(true, std::memory_order_relaxed);
    cache.notifyCancellation();

    PackAcquireResult resA = futA.get();
    EXPECT_FALSE(resA.ok);
    EXPECT_TRUE(resA.cancelled);
    EXPECT_EQ(resA.pack, nullptr);
    ASSERT_NE(observedLoaderCancel, nullptr);
    EXPECT_FALSE(observedLoaderCancel->load(std::memory_order_relaxed));

    // Release loader -> Waiter B must succeed.
    {
        std::lock_guard<std::mutex> lk(gateMutex);
        allowLoaderProceed = true;
    }
    gateCv.notify_all();

    PackAcquireResult resB = futB.get();
    ASSERT_TRUE(resB.ok) << resB.error;
    EXPECT_FALSE(resB.cancelled);
    ASSERT_NE(resB.pack, nullptr);
    EXPECT_EQ(cache.stats().loads_started, 1u);
    EXPECT_EQ(cache.stats().loads_completed, 1u);
}

TEST(GameDataCacheTest, AllWaitersCancelAbortsUnderlyingLoadAndAllowsFreshAcquire) {
    GameDataCache cache;
    const fs::path manifest = satisfactoryFixturePath();

    std::mutex gateMutex;
    std::condition_variable gateCv;
    bool loaderEntered = false;
    bool allowLoaderProceed = false;
    const std::atomic<bool>* observedLoaderCancel = nullptr;

    cache.setPreLoadHookForTesting([&](const fs::path&, const std::atomic<bool>* loaderCancel) {
        std::unique_lock<std::mutex> lk(gateMutex);
        loaderEntered = true;
        observedLoaderCancel = loaderCancel;
        gateCv.notify_all();
        gateCv.wait(lk, [&]() { return allowLoaderProceed || (loaderCancel && loaderCancel->load()); });
    });

    std::atomic<bool> cancelA{false};
    std::atomic<bool> cancelB{false};

    auto futA = std::async(std::launch::async, [&]() {
        return cache.acquire(manifest, &cancelA);
    });
    auto futB = std::async(std::launch::async, [&]() {
        return cache.acquire(manifest, &cancelB);
    });

    {
        std::unique_lock<std::mutex> lk(gateMutex);
        ASSERT_TRUE(gateCv.wait_for(lk, std::chrono::seconds(5), [&]() { return loaderEntered; }));
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (cache.stats().in_flight_joins < 1 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    ASSERT_EQ(cache.stats().in_flight_joins, 1u);

    // Cancel both waiters.
    cancelA.store(true, std::memory_order_relaxed);
    cancelB.store(true, std::memory_order_relaxed);
    cache.notifyCancellation();

    PackAcquireResult resA = futA.get();
    PackAcquireResult resB = futB.get();
    EXPECT_TRUE(resA.cancelled);
    EXPECT_TRUE(resB.cancelled);
    ASSERT_NE(observedLoaderCancel, nullptr);
    EXPECT_TRUE(observedLoaderCancel->load(std::memory_order_relaxed));

    // Unblock hook cleanly and remove hook for a fresh acquire.
    cache.setPreLoadHookForTesting(nullptr);
    {
        std::lock_guard<std::mutex> lk(gateMutex);
        allowLoaderProceed = true;
    }
    gateCv.notify_all();

    // Immediate fresh acquire must not join the aborting in-flight load and must succeed.
    PackAcquireResult resFresh = cache.acquire(manifest);
    ASSERT_TRUE(resFresh.ok) << resFresh.error;
    EXPECT_FALSE(resFresh.cancelled);
    ASSERT_NE(resFresh.pack, nullptr);
}

TEST(GameDataCacheTest, EpochInvalidationReloadsWhilePreservingExistingHolders) {
    GameDataCache cache;
    const fs::path manifest = satisfactoryFixturePath();

    auto res1 = cache.acquire(manifest);
    ASSERT_TRUE(res1.ok);
    const uint64_t epochBefore = cache.epoch();

    cache.invalidateAll();
    EXPECT_EQ(cache.epoch(), epochBefore + 1);
    EXPECT_EQ(cache.residentCount(), 0u);

    // Old holder remains intact
    ASSERT_NE(res1.pack, nullptr);
    EXPECT_FALSE(res1.pack->game_data->recipes.empty());

    // New acquire reloads a fresh LoadedPack
    auto res2 = cache.acquire(manifest);
    ASSERT_TRUE(res2.ok);
    EXPECT_FALSE(res2.from_cache);
    EXPECT_NE(res2.pack.get(), res1.pack.get());
    EXPECT_EQ(cache.stats().loads_started, 2u);
}

TEST(GameDataCacheTest, ManifestFileModificationInvalidatesCacheKeyAutomatically) {
    TempPackDir dir("mtime_change");
    const fs::path manifest = writeSyntheticShardedPack(dir, "mut_game", "1.0", "Original Name", 1, 5);

    GameDataCache cache;
    auto res1 = cache.acquire(manifest);
    ASSERT_TRUE(res1.ok);
    EXPECT_EQ(res1.pack->game_data->game.name, "Original Name");

    // Rewrite manifest with different size (and bumped mtime) while res1.pack is still alive.
    writeSyntheticShardedPack(dir, "mut_game", "1.0", "Updated Much Longer Game Name", 1, 5);

    auto res2 = cache.acquire(manifest);
    ASSERT_TRUE(res2.ok);
    EXPECT_FALSE(res2.from_cache);
    EXPECT_EQ(res2.pack->game_data->game.name, "Updated Much Longer Game Name");
    EXPECT_NE(res2.pack.get(), res1.pack.get());
}

// ============================================================================
// 4. Side-Effect-Free ProjectIO Helpers & Concurrent FactorySolver Tests
// ============================================================================

TEST(ProjectIOHeadlessTest, ReadHeaderResolveManifestAndDeserializeWithoutSideEffects) {
    TempPackDir dir("proj_headless");
    const fs::path packV1 = dir.path() / "packs" / "mygame" / "v1" / "game.json";
    const fs::path packV2 = dir.path() / "packs" / "mygame" / "v2" / "game.json";
    {
        TempPackDir tmpV1("v1_unused");
        (void)tmpV1;
    }
    const std::string v1Json = R"JSON({
        "schema_version": 4,
        "game": { "id": "mygame", "name": "My Game", "data_version": "1.0" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "resources": [
            { "id": "ore", "name": "Ore", "kind": "item" },
            { "id": "ingot", "name": "Ingot", "kind": "item" }
        ],
        "machines": [
            { "id": "furnace", "name": "Furnace", "speed": 1.0 }
        ],
        "recipes": [
            { "id": "smelt", "name": "Smelt", "time": 2.0, "machines": ["furnace"],
              "in": [["ore", 1]], "out": [["ingot", 1]] }
        ]
    })JSON";
    const std::string v2Json = R"JSON({
        "schema_version": 4,
        "game": { "id": "mygame", "name": "My Game", "data_version": "2.0" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "resources": [
            { "id": "ore", "name": "Ore", "kind": "item" },
            { "id": "ingot", "name": "Ingot", "kind": "item" }
        ],
        "machines": [
            { "id": "furnace", "name": "Furnace", "speed": 1.0 }
        ],
        "recipes": [
            { "id": "smelt", "name": "Smelt", "time": 2.0, "machines": ["furnace"],
              "in": [["ore", 1]], "out": [["ingot", 1]] }
        ]
    })JSON";
    dir.writeFile("packs/mygame/v1/game.json", v1Json);
    dir.writeFile("packs/mygame/v2/game.json", v2Json);

    GameDataCache cache;
    auto acquiredV2 = cache.acquire(packV2);
    ASSERT_TRUE(acquiredV2.ok) << acquiredV2.error;

    // Build and save a project with a known root camera and node
    FactoryGraph origGraph(acquiredV2.pack->game_data);
    const uint64_t nid = origGraph.addNode("Smelter 1", "smelt", "furnace");
    ASSERT_NE(nid, static_cast<uint64_t>(-1));
    const Node* n = origGraph.getNode(nid);
    ASSERT_NE(n, nullptr);
    ASSERT_FALSE(n->output_ports.empty());
    origGraph.setPortConstraint(n->output_ports[0], 60.0);

    const SubgraphCamera expectedCam{Vec2{123.5f, -45.25f}, 0.75f, /*initialized=*/true};
    const fs::path projectPath = dir.path() / "sample.fpp";
    ASSERT_TRUE(ProjectIO::saveProject(projectPath, origGraph, nullptr, &expectedCam));

    // Clear notifications before testing headless helpers: none should be posted!
    NotificationManager::instance().clearNotifications();

    ProjectLoadHeader header;
    std::string headerErr;
    ASSERT_TRUE(ProjectIO::readAndValidateProjectHeader(projectPath, header, headerErr)) << headerErr;
    EXPECT_EQ(header.game_id, "mygame");
    EXPECT_EQ(header.data_version, "2.0");
    EXPECT_TRUE(NotificationManager::instance().getNotificationsSnapshot().empty());

    // Exact version match resolves v2
    const fs::path resolvedV2 = ProjectIO::resolvePackageManifestForProject(
        "mygame", "2.0", dir.path() / "packs");
    EXPECT_EQ(fs::weakly_canonical(resolvedV2), fs::weakly_canonical(packV2));

    // Exact v1 match resolves v1
    const fs::path resolvedV1 = ProjectIO::resolvePackageManifestForProject(
        "mygame", "1.0", dir.path() / "packs");
    EXPECT_EQ(fs::weakly_canonical(resolvedV1), fs::weakly_canonical(packV1));

    // Unknown version falls back to any matching game.id
    const fs::path resolvedFallback = ProjectIO::resolvePackageManifestForProject(
        "mygame", "9.9", dir.path() / "packs");
    EXPECT_FALSE(resolvedFallback.empty());

    // Deserialize purely off-thread style
    ProjectLoadResult loadRes;
    ASSERT_TRUE(ProjectIO::deserializeProjectFromHeader(header, acquiredV2.pack, loadRes)) << loadRes.error;
    EXPECT_TRUE(loadRes.ok);
    ASSERT_NE(loadRes.graph, nullptr);
    EXPECT_EQ(loadRes.graph->getNodes().size(), 1u);
    EXPECT_TRUE(loadRes.root_camera.initialized);
    EXPECT_FLOAT_EQ(loadRes.root_camera.scroll.x, expectedCam.scroll.x);
    EXPECT_FLOAT_EQ(loadRes.root_camera.scroll.y, expectedCam.scroll.y);
    EXPECT_FLOAT_EQ(loadRes.root_camera.zoom, expectedCam.zoom);
    EXPECT_TRUE(NotificationManager::instance().getNotificationsSnapshot().empty());

    // Error path must also post zero notifications
    ProjectLoadHeader badHeader;
    std::string badErr;
    EXPECT_FALSE(ProjectIO::readAndValidateProjectHeader(dir.path() / "does_not_exist.fpp", badHeader, badErr));
    EXPECT_FALSE(badErr.empty());
    EXPECT_TRUE(NotificationManager::instance().getNotificationsSnapshot().empty());
}

TEST(FactorySolverConcurrencyTest, ConcurrentSolvesShareImmutableGameDataSafely) {
    GameDataCache cache;
    auto acquired = cache.acquire(satisfactoryFixturePath());
    ASSERT_TRUE(acquired.ok) << acquired.error;
    ASSERT_NE(acquired.pack, nullptr);

    // Find a simple recipe with >= 1 input and >= 1 output
    std::string recipeId;
    std::string machineId;
    for (const auto& r : acquired.pack->game_data->recipes) {
        if (!r.in.empty() && !r.out.empty() && !r.compatible_machine_ids.empty()) {
            recipeId = r.id;
            machineId = r.compatible_machine_ids.front();
            break;
        }
    }
    ASSERT_FALSE(recipeId.empty());

    constexpr int kThreads = 4;
    std::vector<std::future<double>> futures;
    for (int t = 0; t < kThreads; ++t) {
        futures.push_back(std::async(std::launch::async, [&, t]() -> double {
            FactoryGraph graph(acquired.pack->game_data);
            const uint64_t nid = graph.addNode("Node", recipeId, machineId);
            const Node* n = graph.getNode(nid);
            if (!n || n->output_ports.empty()) return -1.0;
            graph.setPortConstraint(n->output_ports[0], 10.0 * (t + 1));

            FactorySolver solver;
            auto res = solver.solve(graph);
            if (res.status != FactorySolver::SolverResultStatus::SUCCESS) return -1.0;
            const Port* outPort = graph.getPort(n->output_ports[0]);
            return outPort ? outPort->rate : -1.0;
        }));
    }

    for (int t = 0; t < kThreads; ++t) {
        EXPECT_NEAR(futures[t].get(), 10.0 * (t + 1), 1e-6);
    }
}
