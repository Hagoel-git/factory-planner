#include <gtest/gtest.h>

#include "SyntheticPackageGenerator.h"
#include "common/FilesystemUtils.h"
#include "common/StringUtils.h"
#include "core/data/GameDataLoader.h"
#include "core/data/GameDataScanner.h"
#include "core/data/IconPak.h"
#include "core/data/RecipeSearchIndex.h"
#include "services/IconLoader.h"
#include "services/IconSourceResolver.h"
#include "services/SettingsManager.h"

#include <absl/log/log.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

class TempDirGuard {
public:
    explicit TempDirGuard(const std::string& prefix) {
        static std::atomic<uint64_t> counter{0};
        static const uint64_t salt = []() {
            std::random_device rd;
            uint64_t r = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
            uint64_t t = static_cast<uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count());
            return r ^ t;
        }();
        m_path = std::filesystem::temp_directory_path() /
                 ("fp_lazy_icons_test_" + prefix + "_" +
                  std::to_string(salt) + "_" + std::to_string(++counter));
        std::error_code ec;
        std::filesystem::remove_all(m_path, ec);
        std::filesystem::create_directories(m_path, ec);
    }

    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(m_path, ec);
    }

    const std::filesystem::path& path() const { return m_path; }

private:
    std::filesystem::path m_path;
};

void appendU32BE(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
}

uint32_t computeCrc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

uint32_t computeAdler32(const uint8_t* data, size_t len) {
    uint32_t s1 = 1;
    uint32_t s2 = 0;
    for (size_t i = 0; i < len; ++i) {
        s1 = (s1 + data[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    return (s2 << 16) | s1;
}

void appendPngChunk(std::vector<uint8_t>& png, const char type[4], const std::vector<uint8_t>& payload) {
    appendU32BE(png, static_cast<uint32_t>(payload.size()));
    const size_t crcStart = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), payload.begin(), payload.end());
    appendU32BE(png, computeCrc32(png.data() + crcStart, png.size() - crcStart));
}

// Builds a valid 1x1 RGBA PNG carrying a unique color signature (r, g, b, 255).
std::vector<uint8_t> makeTaggedPng1x1(uint8_t r, uint8_t g, uint8_t b) {
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};

    std::vector<uint8_t> ihdr;
    appendU32BE(ihdr, 1); // width
    appendU32BE(ihdr, 1); // height
    ihdr.push_back(8);    // bit depth
    ihdr.push_back(6);    // RGBA
    ihdr.push_back(0);    // compression
    ihdr.push_back(0);    // filter
    ihdr.push_back(0);    // interlace
    appendPngChunk(png, "IHDR", ihdr);

    // Raw scanline: filter byte 0 + 4 RGBA bytes = 5 bytes
    const uint8_t raw[5] = {0, r, g, b, 255};
    std::vector<uint8_t> zlib;
    zlib.push_back(0x78);
    zlib.push_back(0x01);
    zlib.push_back(0x01); // BFINAL=1, BTYPE=00 (stored)
    zlib.push_back(0x05);
    zlib.push_back(0x00);
    zlib.push_back(0xFA);
    zlib.push_back(0xFF);
    zlib.insert(zlib.end(), raw, raw + 5);
    appendU32BE(zlib, computeAdler32(raw, 5));
    appendPngChunk(png, "IDAT", zlib);

    appendPngChunk(png, "IEND", {});
    return png;
}

bool writeBinaryFile(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    if (!bytes.empty()) {
        ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    return ofs.good();
}

DecodedIcon makeDecodedPixel(uint8_t tag, bool fromFallback = false) {
    DecodedIcon d;
    d.found = true;
    d.from_fallback = fromFallback;
    d.width = 1;
    d.height = 1;
    d.rgba = {tag, 10, 20, 255};
    return d;
}

std::filesystem::path findTestDataDir(const std::string& subPath) {
#ifdef FP_TEST_DATA_DIR
    std::error_code ec;
    const std::filesystem::path p = std::filesystem::path(FP_TEST_DATA_DIR) / subPath;
    if (std::filesystem::exists(p, ec)) {
        return p;
    }
#endif
    return {};
}

// Reference multi-field AND filter matching REV-4 RecipeSearchIndex semantics (name/id,
// inputs/outputs name/id, compatible machines name/id, category, and setup items name/id).
std::vector<uint32_t> referenceMultiFieldRecipeFilter(
    const gamedata::GamePackage& pkg,
    std::string_view rawQuery,
    gamedata::RecipeSearchContextKind ctxKind,
    std::string_view ctxResKey) {
    auto lowerStr = [](std::string_view s) {
        std::string out(s);
        std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return out;
    };

    std::vector<std::string> tokens;
    {
        size_t pos = 0;
        while (pos < rawQuery.size()) {
            while (pos < rawQuery.size() && std::isspace(static_cast<unsigned char>(rawQuery[pos]))) ++pos;
            const size_t start = pos;
            while (pos < rawQuery.size() && !std::isspace(static_cast<unsigned char>(rawQuery[pos]))) ++pos;
            if (pos > start) {
                tokens.push_back(lowerStr(rawQuery.substr(start, pos - start)));
            }
        }
    }

    std::vector<uint32_t> out;
    for (size_t idx = 0; idx < pkg.recipes.size(); ++idx) {
        const auto& recipe = pkg.recipes[idx];
        if (ctxKind != gamedata::RecipeSearchContextKind::All) {
            bool compatible = false;
            const auto& targetPorts =
                (ctxKind == gamedata::RecipeSearchContextKind::ProducingResource)
                    ? recipe.out
                    : recipe.in;
            for (const auto& p : targetPorts) {
                if (p.res.value_or("") == ctxResKey) {
                    compatible = true;
                    break;
                }
            }
            if (!compatible) continue;
        }

        auto tokenMatchesRecipe = [&](const std::string& tok) -> bool {
            if (lowerStr(recipe.name).find(tok) != std::string::npos) return true;
            if (lowerStr(recipe.id).find(tok) != std::string::npos) return true;
            if (recipe.category.has_value() && lowerStr(*recipe.category).find(tok) != std::string::npos) return true;
            for (const auto& p : recipe.in) {
                std::string rKey = p.res.value_or("");
                if (rKey.empty()) continue;
                if (lowerStr(rKey).find(tok) != std::string::npos) return true;
                if (const auto* res = pkg.findResource(rKey)) {
                    if (lowerStr(res->name).find(tok) != std::string::npos) return true;
                }
            }
            for (const auto& p : recipe.out) {
                std::string rKey = p.res.value_or("");
                if (rKey.empty()) continue;
                if (lowerStr(rKey).find(tok) != std::string::npos) return true;
                if (const auto* res = pkg.findResource(rKey)) {
                    if (lowerStr(res->name).find(tok) != std::string::npos) return true;
                }
            }
            for (const auto& mId : recipe.compatible_machine_ids) {
                if (lowerStr(mId).find(tok) != std::string::npos) return true;
                if (const auto* m = pkg.findMachine(mId)) {
                    if (lowerStr(m->name).find(tok) != std::string::npos) return true;
                }
            }
            for (const auto& s : recipe.setup) {
                if (lowerStr(s.resource).find(tok) != std::string::npos) return true;
                if (const auto* res = pkg.findResource(s.resource)) {
                    if (lowerStr(res->name).find(tok) != std::string::npos) return true;
                }
            }
            return false;
        };

        bool allMatch = true;
        for (const auto& tok : tokens) {
            if (!tokenMatchesRecipe(tok)) {
                allMatch = false;
                break;
            }
        }
        if (allMatch) {
            out.push_back(static_cast<uint32_t>(idx));
        }
    }
    return out;
}

// ============================================================================
// 1. IconLoader (GL-free scheduling core — §4.1, §9)
// ============================================================================

TEST(IconLoaderTest, DedupAndLifoPopOrder) {
    constexpr TextureHandle kLoading = 1;
    constexpr TextureHandle kMissing = 2;

    std::vector<std::string> decodedOrder;
    TextureHandle nextHandle = 100;

    IconLoaderConfig cfg;
    cfg.loading_placeholder = kLoading;
    cfg.missing_placeholder = kMissing;
    cfg.auto_start_workers = false;
    cfg.decode_fn = [&](const IconRef& ref, uint64_t, size_t) {
        decodedOrder.push_back(ref.id);
        return makeDecodedPixel(static_cast<uint8_t>(decodedOrder.size()));
    };
    cfg.upload_fn = [&](const uint8_t*, int, int) { return nextHandle++; };

    IconLoader loader(std::move(cfg));
    loader.beginFrame(1);

    // Enqueue A, B, C, then re-touch A (deduplicates A and promotes A to top of LIFO stack).
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "a", "A"}), kLoading);
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "b", "B"}), kLoading);
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "c", "C"}), kLoading);
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "a", "A"}), kLoading);

    EXPECT_EQ(loader.stats().pending_requests, 3u);
    EXPECT_TRUE(loader.busy());

    // LIFO order after promoting A: A, C, B.
    while (loader.stepWorkerOnce()) {}
    ASSERT_EQ(decodedOrder.size(), 3u);
    EXPECT_EQ(decodedOrder[0], "a");
    EXPECT_EQ(decodedOrder[1], "c");
    EXPECT_EQ(decodedOrder[2], "b");

    // Next frame uploads all 3; subsequent get() returns resident handles without re-decoding.
    loader.beginFrame(2);
    EXPECT_FALSE(loader.busy());
    const TextureHandle ha = loader.get({"pkg", IconKind::Resource, "a", "A"});
    const TextureHandle hb = loader.get({"pkg", IconKind::Resource, "b", "B"});
    const TextureHandle hc = loader.get({"pkg", IconKind::Resource, "c", "C"});
    EXPECT_GE(ha, 100u);
    EXPECT_GE(hb, 100u);
    EXPECT_GE(hc, 100u);
    EXPECT_NE(ha, hb);
    EXPECT_NE(hb, hc);
    EXPECT_EQ(decodedOrder.size(), 3u);
}

TEST(IconLoaderTest, StaleRequestDropAndCleanReRequestOnRescroll) {
    constexpr TextureHandle kLoading = 1;
    constexpr TextureHandle kMissing = 2;

    std::vector<std::string> decoded;
    TextureHandle nextHandle = 100;

    IconLoaderConfig cfg;
    cfg.loading_placeholder = kLoading;
    cfg.missing_placeholder = kMissing;
    cfg.stale_frame_window = 2;
    cfg.auto_start_workers = false;
    cfg.decode_fn = [&](const IconRef& ref, uint64_t, size_t) {
        decoded.push_back(ref.id);
        return makeDecodedPixel(42);
    };
    cfg.upload_fn = [&](const uint8_t*, int, int) { return nextHandle++; };

    IconLoader loader(std::move(cfg));

    // Frame 10: request old_item and kept_item.
    loader.beginFrame(10);
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "old_item", "Old"}), kLoading);
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "kept_item", "Kept"}), kLoading);

    // Frame 12: touch kept_item only; old_item is still within N-2 (12 - 10 == 2).
    loader.beginFrame(12);
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "kept_item", "Kept"}), kLoading);

    // Frame 13: old_item was last touched at frame 10 -> 13 - 10 = 3 > 2 -> stale drop!
    // kept_item was touched at frame 12 -> 13 - 12 = 1 <= 2 -> still decoded!
    loader.beginFrame(13);
    while (loader.stepWorkerOnce()) {}

    ASSERT_EQ(decoded.size(), 1u);
    EXPECT_EQ(decoded[0], "kept_item");
    EXPECT_EQ(loader.stats().dropped_stale_frame, 1u);

    loader.beginFrame(14);
    EXPECT_GE(loader.get({"pkg", IconKind::Resource, "kept_item", "Kept"}), 100u);

    // Scroll back to old_item: since it was dropped cleanly (not cached missing), it re-requests!
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "old_item", "Old"}), kLoading);
    EXPECT_TRUE(loader.stepWorkerOnce());
    ASSERT_EQ(decoded.size(), 2u);
    EXPECT_EQ(decoded[1], "old_item");
    loader.beginFrame(15);
    EXPECT_GE(loader.get({"pkg", IconKind::Resource, "old_item", "Old"}), 100u);
}

TEST(IconLoaderTest, UploadBudgetRespectsCountAndTimeCapAndKeepsBusyTrue) {
    constexpr TextureHandle kLoading = 1;
    constexpr TextureHandle kMissing = 2;

    // Part A: count cap (4 per frame, 10 ready items -> 4 + 4 + 2 across 3 frames).
    {
        size_t uploadCalls = 0;
        TextureHandle nextHandle = 100;
        IconLoaderConfig cfg;
        cfg.loading_placeholder = kLoading;
        cfg.missing_placeholder = kMissing;
        cfg.max_uploads_per_frame = 4;
        cfg.max_upload_time_ms = 1000.0;
        cfg.auto_start_workers = false;
        cfg.decode_fn = [](const IconRef&, uint64_t, size_t) { return makeDecodedPixel(7); };
        cfg.upload_fn = [&](const uint8_t*, int, int) {
            ++uploadCalls;
            return nextHandle++;
        };

        IconLoader loader(std::move(cfg));
        loader.beginFrame(1);
        for (int i = 0; i < 10; ++i) {
            EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "r" + std::to_string(i), ""}), kLoading);
        }
        while (loader.stepWorkerOnce()) {}
        EXPECT_EQ(loader.stats().ready_to_upload, 10u);

        loader.beginFrame(2);
        EXPECT_EQ(uploadCalls, 4u);
        EXPECT_TRUE(loader.busy());

        loader.beginFrame(3);
        EXPECT_EQ(uploadCalls, 8u);
        EXPECT_TRUE(loader.busy());

        loader.beginFrame(4);
        EXPECT_EQ(uploadCalls, 10u);
        EXPECT_FALSE(loader.busy());
    }

    // Part B: time cap (1.5 ms cap with mock clock advancing 0.6 ms per upload -> at most 3 uploads/frame).
    {
        auto mockNow = std::chrono::steady_clock::time_point{};
        size_t uploadCalls = 0;
        TextureHandle nextHandle = 500;

        IconLoaderConfig cfg;
        cfg.loading_placeholder = kLoading;
        cfg.missing_placeholder = kMissing;
        cfg.max_uploads_per_frame = 64;
        cfg.max_upload_time_ms = 1.5;
        cfg.auto_start_workers = false;
        cfg.now_fn = [&]() { return mockNow; };
        cfg.decode_fn = [](const IconRef&, uint64_t, size_t) { return makeDecodedPixel(9); };
        cfg.upload_fn = [&](const uint8_t*, int, int) {
            ++uploadCalls;
            mockNow += std::chrono::microseconds(600); // 0.6 ms per upload
            return nextHandle++;
        };

        IconLoader loader(std::move(cfg));
        loader.beginFrame(1);
        for (int i = 0; i < 6; ++i) {
            loader.get({"pkg", IconKind::Resource, "t" + std::to_string(i), ""});
        }
        while (loader.stepWorkerOnce()) {}

        // t=0.0 -> upload #1 (t=0.6) -> upload #2 (t=1.2) -> upload #3 (t=1.8 >= 1.5) -> stop.
        loader.beginFrame(2);
        EXPECT_EQ(uploadCalls, 3u);
        EXPECT_TRUE(loader.busy());

        loader.beginFrame(3);
        EXPECT_EQ(uploadCalls, 6u);
        EXPECT_FALSE(loader.busy());
    }
}

TEST(IconLoaderTest, LruEvictionNeverEvictsCurrentOrPreviousFrameTextures) {
    constexpr TextureHandle kLoading = 1;
    constexpr TextureHandle kMissing = 2;

    TextureHandle nextHandle = 200;
    std::vector<TextureHandle> freed;

    IconLoaderConfig cfg;
    cfg.loading_placeholder = kLoading;
    cfg.missing_placeholder = kMissing;
    cfg.max_resident_textures = 2;
    cfg.auto_start_workers = false;
    cfg.decode_fn = [](const IconRef& ref, uint64_t, size_t) {
        if (ref.id == "missing_one") {
            return DecodedIcon{}; // found = false
        }
        return makeDecodedPixel(11);
    };
    cfg.upload_fn = [&](const uint8_t*, int, int) { return nextHandle++; };
    cfg.free_fn = [&](TextureHandle h) { freed.push_back(h); };

    IconLoader loader(std::move(cfg));

    // Frame 1: request a, b, c, and missing_one.
    loader.beginFrame(1);
    loader.get({"pkg", IconKind::Resource, "a", ""});
    loader.get({"pkg", IconKind::Resource, "b", ""});
    loader.get({"pkg", IconKind::Resource, "c", ""});
    loader.get({"pkg", IconKind::Resource, "missing_one", ""});
    while (loader.stepWorkerOnce()) {}

    // Frame 2: uploads a, b, c (all stamped frame 2) + caches missing_one.
    // Even though 3 > max_resident_textures (2), NONE can be evicted because all are frame 2 (current frame).
    loader.beginFrame(2);
    EXPECT_EQ(loader.stats().resident_textures, 3u);
    EXPECT_EQ(loader.stats().missing_entries, 1u);
    EXPECT_TRUE(freed.empty());
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "missing_one", ""}), kMissing);

    // Frame 3: all 3 textures were last used on frame 2 == currentFrame - 1 (previous frame) -> STILL protected!
    loader.beginFrame(3);
    EXPECT_EQ(loader.stats().resident_textures, 3u);
    EXPECT_TRUE(freed.empty());

    // Touch "b" and "c" on frame 3 so "a" becomes the oldest (last used frame 2).
    const TextureHandle hb = loader.get({"pkg", IconKind::Resource, "b", ""});
    const TextureHandle hc = loader.get({"pkg", IconKind::Resource, "c", ""});
    EXPECT_GE(hb, 200u);
    EXPECT_GE(hc, 200u);

    // Frame 4: "a" was last used on frame 2 (2 + 1 < 4) -> safe to evict; "b" & "c" remain resident!
    loader.beginFrame(4);
    EXPECT_EQ(loader.stats().resident_textures, 2u);
    ASSERT_EQ(freed.size(), 1u);
    EXPECT_EQ(loader.stats().evicted_count, 1u);

    // Evicted key "a" requests again cleanly and reloads.
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "a", ""}), kLoading);
    EXPECT_TRUE(loader.stepWorkerOnce());
    loader.beginFrame(5);
    EXPECT_GE(loader.get({"pkg", IconKind::Resource, "a", ""}), 200u);
    // "b" and "c" were frame 3 (3 + 1 < 5) so one of them was evicted when "a" pushed resident > 2.
    EXPECT_EQ(loader.stats().resident_textures, 2u);
}

TEST(IconLoaderTest, GenerationDiscardOnInvalidateAndDeferredFree) {
    constexpr TextureHandle kLoading = 1;
    constexpr TextureHandle kMissing = 2;

    TextureHandle nextHandle = 300;
    std::vector<TextureHandle> freed;

    IconLoaderConfig cfg;
    cfg.loading_placeholder = kLoading;
    cfg.missing_placeholder = kMissing;
    cfg.auto_start_workers = false;
    cfg.decode_fn = [](const IconRef&, uint64_t, size_t) { return makeDecodedPixel(55); };
    cfg.upload_fn = [&](const uint8_t*, int, int) { return nextHandle++; };
    cfg.free_fn = [&](TextureHandle h) { freed.push_back(h); };

    IconLoader loader(std::move(cfg));

    // Frame 1: request pkg1:a (uploaded frame 2) and pkg2:x (uploaded frame 2).
    loader.beginFrame(1);
    loader.get({"pkg1", IconKind::Resource, "a", ""});
    loader.get({"pkg2", IconKind::Resource, "x", ""});
    while (loader.stepWorkerOnce()) {}

    loader.beginFrame(2);
    const TextureHandle ha = loader.get({"pkg1", IconKind::Resource, "a", ""});
    const TextureHandle hx = loader.get({"pkg2", IconKind::Resource, "x", ""});
    EXPECT_GE(ha, 300u);
    EXPECT_GE(hx, 300u);

    // Also enqueue pkg1:b and decode it into ready queue BEFORE invalidating pkg1.
    loader.get({"pkg1", IconKind::Resource, "b", ""});
    EXPECT_TRUE(loader.stepWorkerOnce());

    // Invalidate pkg1 on frame 2:
    // - pkg1:a was used on frame 2, so its GL free is deferred until frame 4 (safe for in-flight draw list).
    // - pkg1:b ready result is purged / discarded.
    // - pkg2:x remains untouched!
    loader.invalidate("pkg1");
    EXPECT_EQ(loader.get({"pkg2", IconKind::Resource, "x", ""}), hx);
    EXPECT_TRUE(freed.empty()); // deferred because ha was used on frame 2
    EXPECT_EQ(loader.stats().deferred_frees, 1u);

    // Frame 3: still protected (2 >= 3 - 1).
    loader.beginFrame(3);
    EXPECT_TRUE(freed.empty());

    // Frame 4: deferred free executes.
    loader.beginFrame(4);
    ASSERT_EQ(freed.size(), 1u);
    EXPECT_EQ(freed[0], ha);
    EXPECT_EQ(loader.stats().deferred_frees, 0u);

    // Verify stale in-flight decode result discarded when generation bumps mid-flight.
    loader.get({"pkg1", IconKind::Resource, "c", ""});
    EXPECT_TRUE(loader.stepWorkerOnce()); // pushes generation G into ready queue
    // Bump global generation via invalidateAll before beginFrame.
    loader.invalidateAll();
    loader.beginFrame(6); // hx was frame 2 (2 + 1 < 6) so hx freed immediately on invalidateAll!
    EXPECT_EQ(loader.stats().resident_textures, 0u);
    EXPECT_EQ(freed.size(), 2u);
}

TEST(IconLoaderTest, InvalidateFallbackAndMissingRetainsDirectTextures) {
    constexpr TextureHandle kLoading = 1;
    constexpr TextureHandle kMissing = 2;

    TextureHandle nextHandle = 400;
    std::vector<TextureHandle> freed;

    IconLoaderConfig cfg;
    cfg.loading_placeholder = kLoading;
    cfg.missing_placeholder = kMissing;
    cfg.auto_start_workers = false;
    cfg.decode_fn = [](const IconRef& ref, uint64_t, size_t) {
        if (ref.id == "direct") return makeDecodedPixel(1, /*fromFallback=*/false);
        if (ref.id == "fallback") return makeDecodedPixel(2, /*fromFallback=*/true);
        return DecodedIcon{}; // missing
    };
    cfg.upload_fn = [&](const uint8_t*, int, int) { return nextHandle++; };
    cfg.free_fn = [&](TextureHandle h) { freed.push_back(h); };

    IconLoader loader(std::move(cfg));
    loader.beginFrame(1);
    loader.get({"pkg", IconKind::Resource, "direct", ""});
    loader.get({"pkg", IconKind::Resource, "fallback", ""});
    loader.get({"pkg", IconKind::Resource, "none", ""});
    while (loader.stepWorkerOnce()) {}

    loader.beginFrame(2);
    const TextureHandle hDirect = loader.get({"pkg", IconKind::Resource, "direct", ""});
    const TextureHandle hFallback = loader.get({"pkg", IconKind::Resource, "fallback", ""});
    EXPECT_GE(hDirect, 400u);
    EXPECT_GE(hFallback, 400u);
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "none", ""}), kMissing);

    loader.beginFrame(5); // advance past protection window so frees happen immediately
    loader.invalidateFallbackAndMissing();

    // Direct icon survives; fallback and missing are cleared.
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "direct", ""}), hDirect);
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "fallback", ""}), kLoading);
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "none", ""}), kLoading);
    ASSERT_EQ(freed.size(), 1u);
    EXPECT_EQ(freed[0], hFallback);
}

TEST(IconLoaderTest, GetReportsIsReadyFlagForOptionIcons) {
    constexpr TextureHandle kLoading = 1;
    constexpr TextureHandle kMissing = 2;

    TextureHandle nextHandle = 500;
    IconLoaderConfig cfg;
    cfg.loading_placeholder = kLoading;
    cfg.missing_placeholder = kMissing;
    cfg.auto_start_workers = false;
    cfg.decode_fn = [](const IconRef& ref, uint64_t, size_t) {
        if (ref.kind == IconKind::Option && ref.id == "node_purity/pure") {
            return makeDecodedPixel(77);
        }
        return DecodedIcon{};
    };
    cfg.upload_fn = [&](const uint8_t*, int, int) { return nextHandle++; };
    cfg.free_fn = [](TextureHandle) {};

    IconLoader loader(std::move(cfg));
    loader.beginFrame(1);

    // Empty ID returns missing placeholder with isReady == false.
    bool isReady = true;
    EXPECT_EQ(loader.get({"pkg", IconKind::Option, "", ""}, &isReady), kMissing);
    EXPECT_FALSE(isReady);

    // Present option: frame 1 miss enqueues and returns kLoading with isReady == false.
    isReady = true;
    EXPECT_EQ(loader.get({"pkg", IconKind::Option, "node_purity/pure", ""}, &isReady), kLoading);
    EXPECT_FALSE(isReady);

    // Repeating while queued/in-flight still returns kLoading with isReady == false.
    isReady = true;
    EXPECT_EQ(loader.get({"pkg", IconKind::Option, "node_purity/pure", ""}, &isReady), kLoading);
    EXPECT_FALSE(isReady);

    // Missing option: also enqueues on frame 1 with isReady == false.
    isReady = true;
    EXPECT_EQ(loader.get({"pkg", IconKind::Option, "node_purity/missing", ""}, &isReady), kLoading);
    EXPECT_FALSE(isReady);

    while (loader.stepWorkerOnce()) {}

    // Frame 2: uploads present option; caches absent option as Missing.
    loader.beginFrame(2);
    isReady = false;
    const TextureHandle pureHandle =
        loader.get({"pkg", IconKind::Option, "node_purity/pure", ""}, &isReady);
    EXPECT_GE(pureHandle, 500u);
    EXPECT_TRUE(isReady);

    isReady = true;
    EXPECT_EQ(loader.get({"pkg", IconKind::Option, "node_purity/missing", ""}, &isReady), kMissing);
    EXPECT_FALSE(isReady);
}

TEST(IconLoaderTest, MultiThreadedWorkerPoolConvergesAndShutsDownCleanly) {
    constexpr TextureHandle kLoading = 1;
    constexpr TextureHandle kMissing = 2;

    std::atomic<TextureHandle> nextHandle{1000};
    std::atomic<size_t> freedCount{0};

    IconLoaderConfig cfg;
    cfg.loading_placeholder = kLoading;
    cfg.missing_placeholder = kMissing;
    cfg.worker_count = 2;
    cfg.auto_start_workers = true;
    cfg.decode_fn = [](const IconRef& ref, uint64_t, size_t) {
        if (ref.id == "missing") return DecodedIcon{};
        return makeDecodedPixel(99);
    };
    cfg.upload_fn = [&](const uint8_t*, int, int) { return nextHandle.fetch_add(1); };
    cfg.free_fn = [&](TextureHandle) { freedCount.fetch_add(1); };

    IconLoader loader(std::move(cfg));
    uint64_t frame = 1;
    loader.beginFrame(frame);

    const int count = 40;
    for (int i = 0; i < count; ++i) {
        EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "item_" + std::to_string(i), ""}), kLoading);
    }
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "missing", ""}), kLoading);
    EXPECT_TRUE(loader.busy());

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (loader.busy() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        loader.beginFrame(++frame);
    }
    ASSERT_FALSE(loader.busy());

    for (int i = 0; i < count; ++i) {
        EXPECT_GE(loader.get({"pkg", IconKind::Resource, "item_" + std::to_string(i), ""}), 1000u);
    }
    EXPECT_EQ(loader.get({"pkg", IconKind::Resource, "missing", ""}), kMissing);

    loader.shutdown();
    EXPECT_EQ(freedCount.load(), static_cast<size_t>(count));
}

// ============================================================================
// 2. IconSourceResolver — T8, "No Icons" Mode & Cross-Pack Fallback (§4.2, §4.3, §9)
// ============================================================================

TEST(IconSourceResolverTest, T8PrecedenceRootPakOverIconPakOverLoose) {
    TempDirGuard tmp("t8_order");
    const auto pkgRoot = tmp.path() / "pkg";
    const auto iconRoot = pkgRoot / "icons";

    const auto pngRootPak = makeTaggedPng1x1(10, 0, 0);
    const auto pngIconPak = makeTaggedPng1x1(20, 0, 0);
    const auto pngLoose = makeTaggedPng1x1(30, 0, 0);

    // root icons.pak has "iron"
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            pkgRoot / "icons.pak",
            {gamedata::IconPakInput{"resources/iron", "iron", {}, pngRootPak, 1, 1}},
            &err)) << err;
    }
    // icon_root/icons.pak has "iron" (shadowed by root pak) and "copper"
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            iconRoot / "icons.pak",
            {
                gamedata::IconPakInput{"resources/iron", "iron", {}, pngIconPak, 1, 1},
                gamedata::IconPakInput{"resources/copper", "copper", {}, pngIconPak, 1, 1},
            },
            &err)) << err;
    }
    // loose PNGs have "iron", "copper" (both shadowed), and "coal"
    ASSERT_TRUE(writeBinaryFile(iconRoot / "resources" / "iron.png", pngLoose));
    ASSERT_TRUE(writeBinaryFile(iconRoot / "resources" / "copper.png", pngLoose));
    ASSERT_TRUE(writeBinaryFile(iconRoot / "resources" / "coal.png", pngLoose));

    IconSourceResolver resolver;
    const std::string pkgId = resolver.registerPackage({
        "", "testgame", pkgRoot, iconRoot
    });

    WorkerPakStreams streams;
    auto rIron = resolver.resolve({pkgId, IconKind::Resource, "iron", "Iron"}, streams);
    ASSERT_TRUE(rIron.has_value());
    EXPECT_EQ(rIron->bytes, pngRootPak);
    EXPECT_FALSE(rIron->from_fallback);

    auto rCopper = resolver.resolve({pkgId, IconKind::Resource, "copper", "Copper"}, streams);
    ASSERT_TRUE(rCopper.has_value());
    EXPECT_EQ(rCopper->bytes, pngIconPak);
    EXPECT_FALSE(rCopper->from_fallback);

    auto rCoal = resolver.resolve({pkgId, IconKind::Resource, "coal", "Coal"}, streams);
    ASSERT_TRUE(rCoal.has_value());
    EXPECT_EQ(rCoal->bytes, pngLoose);
    EXPECT_FALSE(rCoal->from_fallback);

    auto rMissing = resolver.resolve({pkgId, IconKind::Resource, "uranium", "Uranium"}, streams);
    EXPECT_FALSE(rMissing.has_value());
}

TEST(IconSourceResolverTest, CorruptPakAndCorruptBlobHandledGracefully) {
    TempDirGuard tmp("corrupt_pak");
    const auto pkgRoot = tmp.path() / "pkg";
    const auto iconRoot = pkgRoot / "icons";

    // Write garbage bytes as <package_root>/icons.pak, and a valid loose PNG as fallback.
    ASSERT_TRUE(writeBinaryFile(pkgRoot / "icons.pak", {'B', 'A', 'D', '!', 1, 2, 3, 4}));
    const auto pngGood = makeTaggedPng1x1(77, 88, 99);
    ASSERT_TRUE(writeBinaryFile(iconRoot / "resources" / "good.png", pngGood));

    // Also build a pak with a corrupt blob in another package.
    const auto pakPkgRoot = tmp.path() / "pak_pkg";
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            pakPkgRoot / "icons.pak",
            {
                gamedata::IconPakInput{"resources/badblob", "badblob", {}, {'N', 'O', 'T', 'P', 'N', 'G'}, 1, 1},
                gamedata::IconPakInput{"resources/okblob", "okblob", {}, pngGood, 1, 1},
            },
            &err)) << err;
    }

    IconSourceResolver resolver;
    const std::string pkgId1 = resolver.registerPackage({"", "g1", pkgRoot, iconRoot});
    const std::string pkgId2 = resolver.registerPackage({"", "g2", pakPkgRoot, pakPkgRoot / "icons"});

    WorkerPakStreams streams;
    auto r1 = resolver.resolve({pkgId1, IconKind::Resource, "good", "Good"}, streams);
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(r1->bytes, pngGood);

    // Corrupt blob returns missing while sibling valid blob succeeds.
    EXPECT_FALSE(resolver.resolve({pkgId2, IconKind::Resource, "badblob", "Bad"}, streams).has_value());
    auto rOk = resolver.resolve({pkgId2, IconKind::Resource, "okblob", "Ok"}, streams);
    ASSERT_TRUE(rOk.has_value());
    EXPECT_EQ(rOk->bytes, pngGood);
}

TEST(IconSourceResolverTest, NoIconsModeDoesZeroPerKeyFilesystemLookups) {
    TempDirGuard tmp("no_icons");
    const auto pkgRoot = tmp.path() / "iconless_pkg";
    std::filesystem::create_directories(pkgRoot);

    IconSourceResolver resolver;
    const std::string pkgId = resolver.registerPackage({
        "", "gtnh", pkgRoot, pkgRoot / "icons"
    });

    WorkerPakStreams streams;
    for (int i = 0; i < 100; ++i) {
        auto res = resolver.resolve({pkgId, IconKind::Resource, "res_" + std::to_string(i), "Res"}, streams);
        EXPECT_FALSE(res.has_value());
    }

    EXPECT_TRUE(resolver.isPackageIconless(pkgId));
    EXPECT_EQ(resolver.looseStatCount(), 0u);
    EXPECT_EQ(resolver.pakOpenCount(), 0u);
}

TEST(IconSourceResolverTest, CrossPackFallbackRulesAndPrecedence) {
    TempDirGuard tmp("fallback_rules");

    // Current package: game "gtnh", v2.7 (icon-less).
    const auto curRoot = tmp.path() / "gtnh" / "2.7";
    std::filesystem::create_directories(curRoot);

    // Same-game sibling 1 (scan order #1): game "gtnh", v2.6.
    const auto gtnhSiblingRoot = tmp.path() / "gtnh" / "2.6";
    const auto pngSameGame = makeTaggedPng1x1(11, 11, 11);
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            gtnhSiblingRoot / "icons.pak",
            {
                gamedata::IconPakInput{"resources/same-game-item", "same-game-item", {}, pngSameGame, 1, 1},
            },
            &err)) << err;
    }

    // Priority #1 game: "factorio" (pak).
    const auto facRoot = tmp.path() / "factorio" / "2.0";
    const auto pngFacExact = makeTaggedPng1x1(22, 1, 1);
    const auto pngFacByNameA = makeTaggedPng1x1(22, 2, 1);
    const auto pngFacByNameB = makeTaggedPng1x1(22, 2, 2);
    const auto pngFacMach = makeTaggedPng1x1(22, 3, 1);
    const auto pngFacOpt = makeTaggedPng1x1(22, 4, 1);
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            facRoot / "icons.pak",
            {
                // Same-game item also exists here to prove same-game wins over fallback.order!
                gamedata::IconPakInput{"resources/same-game-item", "same-game-item", {}, makeTaggedPng1x1(99, 0, 0), 1, 1},
                // Exact key vs name_slug test: exact key "resources/iron-plate" AND different key with same name_slug.
                gamedata::IconPakInput{"resources/iron-plate", "different-name", {}, pngFacExact, 1, 1},
                // Tie-breaking by key byte order within one pack: "a-copper" < "z-copper", both slug "copper-plate".
                gamedata::IconPakInput{"resources/a-copper", "copper-plate", {}, pngFacByNameA, 1, 1},
                gamedata::IconPakInput{"resources/z-copper", "copper-plate", {}, pngFacByNameB, 1, 1},
                // Machine with slug "smelter" (must NOT match a Resource named "Smelter").
                gamedata::IconPakInput{"machines/electric-furnace", "smelter", {}, pngFacMach, 1, 1},
                // Option icon (exact key only).
                gamedata::IconPakInput{"options/tiers/hv", "", {}, pngFacOpt, 1, 1},
            },
            &err)) << err;
    }

    // Priority #2 game: "satisfactory" (pak).
    const auto satRoot = tmp.path() / "satisfactory" / "1.1";
    const auto pngSatOnly = makeTaggedPng1x1(33, 1, 1);
    const auto pngSatCopper = makeTaggedPng1x1(33, 2, 1);
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            satRoot / "icons.pak",
            {
                gamedata::IconPakInput{"resources/iron-plate", "iron-plate", {}, makeTaggedPng1x1(33, 9, 9), 1, 1},
                gamedata::IconPakInput{"resources/copper-plate", "copper-plate", {}, pngSatCopper, 1, 1},
                gamedata::IconPakInput{"resources/concrete", "concrete", {}, pngSatOnly, 1, 1},
                gamedata::IconPakInput{"resources/smelter-item", "smelter", {}, makeTaggedPng1x1(33, 7, 7), 1, 1},
            },
            &err)) << err;
    }

    // Priority #3 game: "loose_dev" (loose PNGs only -> matches by exact key ONLY, not name_slug).
    const auto looseRoot = tmp.path() / "loose_dev";
    const auto pngLooseKey = makeTaggedPng1x1(44, 1, 1);
    ASSERT_TRUE(writeBinaryFile(looseRoot / "icons" / "resources" / "dev-key.png", pngLooseKey));

    IconSourceResolver resolver;
    const std::string curId = resolver.registerPackage({"", "gtnh", curRoot, curRoot / "icons"});
    const std::vector<IconPackageDescriptor> scanned = {
        {curId, "gtnh", curRoot, curRoot / "icons"},
        {"", "gtnh", gtnhSiblingRoot, gtnhSiblingRoot / "icons"},
        {"", "factorio", facRoot, facRoot / "icons"},
        {"", "satisfactory", satRoot, satRoot / "icons"},
        {"", "loose_dev", looseRoot, looseRoot / "icons"},
    };
    resolver.setScannedPackages(scanned);

    WorkerPakStreams streams;

    // 1. Disabled by default: nothing resolves via fallback, and candidate paks are NOT opened!
    EXPECT_FALSE(resolver.resolve({curId, IconKind::Resource, "iron-plate", "Iron Plate"}, streams).has_value());
    EXPECT_EQ(resolver.pakOpenCount(), 0u);

    // 2. Enable fallback with order ["factorio", "satisfactory", "loose_dev"].
    IconFallbackSettings fb;
    fb.enabled = true;
    fb.order = {"factorio", "satisfactory", "loose_dev"};
    EXPECT_TRUE(resolver.setFallbackSettings(fb));

    // Same-game sibling pack wins over factorio (and only opens same-game pak lazily!).
    auto rSameGame = resolver.resolve({curId, IconKind::Resource, "same-game-item", "Same Game"}, streams);
    ASSERT_TRUE(rSameGame.has_value());
    EXPECT_TRUE(rSameGame->from_fallback);
    EXPECT_EQ(rSameGame->bytes, pngSameGame);
    EXPECT_EQ(resolver.pakOpenCount(), 1u); // factorio & satisfactory paks still unopened!

    // Priority order: factorio wins over satisfactory for exact key "iron-plate".
    auto rExact = resolver.resolve({curId, IconKind::Resource, "iron-plate", "Iron Plate"}, streams);
    ASSERT_TRUE(rExact.has_value());
    EXPECT_TRUE(rExact->from_fallback);
    EXPECT_EQ(rExact->bytes, pngFacExact);

    // Pack-first + name_slug tie-breaking by key byte order within factorio ("a-copper" < "z-copper").
    auto rNameTie = resolver.resolve({curId, IconKind::Resource, "gt_copper_plate", "Copper Plate"}, streams);
    ASSERT_TRUE(rNameTie.has_value());
    EXPECT_TRUE(rNameTie->from_fallback);
    EXPECT_EQ(rNameTie->bytes, pngFacByNameA);

    // Same kind only: Resource named "Smelter" does NOT match factorio's Machine "electric-furnace" (slug "smelter");
    // it skips factorio and matches satisfactory's Resource "smelter-item" (slug "smelter").
    auto rResSmelter = resolver.resolve({curId, IconKind::Resource, "my_smelter_res", "Smelter"}, streams);
    ASSERT_TRUE(rResSmelter.has_value());
    EXPECT_NE(rResSmelter->bytes, pngFacMach);
    EXPECT_EQ(rResSmelter->bytes, makeTaggedPng1x1(33, 7, 7));

    // Machine named "Smelter" DOES match factorio's Machine "electric-furnace".
    auto rMachSmelter = resolver.resolve({curId, IconKind::Machine, "gt_smelter", "Smelter"}, streams);
    ASSERT_TRUE(rMachSmelter.has_value());
    EXPECT_EQ(rMachSmelter->bytes, pngFacMach);

    // Options fall back ONLY by exact key (never by display name).
    auto rOptExact = resolver.resolve({curId, IconKind::Option, "tiers/hv", "HV"}, streams);
    ASSERT_TRUE(rOptExact.has_value());
    EXPECT_EQ(rOptExact->bytes, pngFacOpt);
    auto rOptNoNameMatch = resolver.resolve({curId, IconKind::Option, "other/hv", "Copper Plate"}, streams);
    EXPECT_FALSE(rOptNoNameMatch.has_value());

    // Loose-only candidate pack matches by exact key only.
    auto rLooseExact = resolver.resolve({curId, IconKind::Resource, "dev-key", "Anything"}, streams);
    ASSERT_TRUE(rLooseExact.has_value());
    EXPECT_EQ(rLooseExact->bytes, pngLooseKey);
    auto rLooseNoName = resolver.resolve({curId, IconKind::Resource, "other-key", "Dev Key"}, streams);
    EXPECT_FALSE(rLooseNoName.has_value());

    // Missing across all packs returns nullopt (-> unknown.png).
    EXPECT_FALSE(resolver.resolve({curId, IconKind::Resource, "totally-absent", "Totally Absent"}, streams).has_value());

    // Reorder priority: ["satisfactory", "factorio"] -> satisfactory now wins for "copper-plate" (exact key) and "iron-plate".
    fb.order = {"satisfactory", "factorio"};
    EXPECT_TRUE(resolver.setFallbackSettings(fb));
    auto rReordered = resolver.resolve({curId, IconKind::Resource, "gt_copper_plate", "Copper Plate"}, streams);
    ASSERT_TRUE(rReordered.has_value());
    EXPECT_EQ(rReordered->bytes, pngSatCopper);

    // Current package is NEVER used as its own fallback (even if same-key missing & same name_slug exists in self).
    const std::string facId = canonicalPackageId(facRoot, facRoot / "icons", "factorio");
    fb.order = {"factorio"};
    resolver.setFallbackSettings(fb);
    auto rSelfSkip = resolver.resolve({facId, IconKind::Resource, "nonexistent-key", "Copper Plate"}, streams);
    EXPECT_FALSE(rSelfSkip.has_value());
}

TEST(IconSourceResolverTest, SettingsChangeInvalidatesCachedFallbackAndMissingInLoader) {
    TempDirGuard tmp("fallback_invalidation");
    const auto curRoot = tmp.path() / "cur";
    const auto otherRoot = tmp.path() / "other";
    std::filesystem::create_directories(curRoot);

    const auto pngOther = makeTaggedPng1x1(66, 77, 88);
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            otherRoot / "icons.pak",
            {gamedata::IconPakInput{"resources/plate", "plate", {}, pngOther, 1, 1}},
            &err)) << err;
    }

    IconSourceResolver resolver;
    const std::string curId = resolver.registerPackage({"", "curgame", curRoot, curRoot / "icons"});
    resolver.setScannedPackages(std::vector<IconPackageDescriptor>{
        {curId, "curgame", curRoot, curRoot / "icons"},
        {"", "othergame", otherRoot, otherRoot / "icons"},
    });

    WorkerPakStreams streams;
    TextureHandle nextHandle = 700;
    constexpr TextureHandle kLoading = 1;
    constexpr TextureHandle kMissing = 2;

    IconLoaderConfig cfg;
    cfg.loading_placeholder = kLoading;
    cfg.missing_placeholder = kMissing;
    cfg.auto_start_workers = false;
    cfg.decode_fn = [&](const IconRef& ref, uint64_t, size_t) {
        auto bytes = resolver.resolve(ref, streams);
        if (!bytes.has_value()) return DecodedIcon{};
        return makeDecodedPixel(bytes->bytes.size() & 0xFFu, bytes->from_fallback);
    };
    cfg.upload_fn = [&](const uint8_t*, int, int) { return nextHandle++; };

    IconLoader loader(std::move(cfg));
    loader.beginFrame(1);

    // Fallback OFF -> cached as Missing.
    EXPECT_EQ(loader.get({curId, IconKind::Resource, "plate", "Plate"}), kLoading);
    EXPECT_TRUE(loader.stepWorkerOnce());
    loader.beginFrame(2);
    EXPECT_EQ(loader.get({curId, IconKind::Resource, "plate", "Plate"}), kMissing);

    // Enable fallback + invalidateFallbackAndMissing -> re-resolves and loads from othergame!
    resolver.setFallbackSettings(IconFallbackSettings{true, {"othergame"}});
    loader.invalidateFallbackAndMissing();

    EXPECT_EQ(loader.get({curId, IconKind::Resource, "plate", "Plate"}), kLoading);
    EXPECT_TRUE(loader.stepWorkerOnce());
    loader.beginFrame(3);
    EXPECT_GE(loader.get({curId, IconKind::Resource, "plate", "Plate"}), 700u);
}

TEST(IconSourceResolverTest, FallbackIdPrecedencePrimaryVariantThenPrimaryBaseThenCrossPack) {
    TempDirGuard tmp("fallback_id_precedence");

    const auto primaryRoot = tmp.path() / "gtnh_primary";
    const auto fallbackRoot = tmp.path() / "gtnh_fallback";
    const auto slugFallbackRoot = tmp.path() / "other_slug_pack";

    const auto pngPrimaryVariantPak = makeTaggedPng1x1(10, 1, 1);
    const auto pngPrimaryVariantLoose = makeTaggedPng1x1(10, 2, 2);
    const auto pngPrimaryBasePak = makeTaggedPng1x1(20, 1, 1);
    const auto pngFallbackVariant = makeTaggedPng1x1(30, 1, 1);
    const auto pngFallbackBase = makeTaggedPng1x1(40, 1, 1);
    const auto pngFallbackSlug = makeTaggedPng1x1(50, 1, 1);

    // Primary pack:
    // - pak has "machines/macerator" (base) and "machines/macerator_lv" (variant)
    // - loose has "machines/macerator_mv.png" (variant without pak entry; must win over pak base!)
    // - neither pak nor loose has "machines/macerator_hv" (must fall back to primary base!)
    // - neither pak nor loose has "machines/compressor" or "machines/compressor_*" (must fall back cross-pack!)
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            primaryRoot / "icons.pak",
            {
                gamedata::IconPakInput{"machines/macerator", "macerator", {}, pngPrimaryBasePak, 1, 1},
                gamedata::IconPakInput{"machines/macerator_lv", "", {}, pngPrimaryVariantPak, 1, 1},
            },
            &err)) << err;
    }
    ASSERT_TRUE(writeBinaryFile(primaryRoot / "icons" / "machines" / "macerator_mv.png", pngPrimaryVariantLoose));

    // Cross-pack #1 ("other1"):
    // - has "machines/macerator_hv" (must LOSE to primary's base "machines/macerator"!)
    // - has "machines/compressor_hv" and "machines/compressor" (for exact variant vs exact fallback_id)
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            fallbackRoot / "icons.pak",
            {
                gamedata::IconPakInput{"machines/macerator_hv", "", {}, pngFallbackVariant, 1, 1},
                gamedata::IconPakInput{"machines/compressor_hv", "", {}, pngFallbackVariant, 1, 1},
                gamedata::IconPakInput{"machines/compressor", "compressor", {}, pngFallbackBase, 1, 1},
            },
            &err)) << err;
    }

    // Cross-pack #2 ("other2"):
    // - has "machines/electric-bender" with name_slug "bender" (for slug fallback)
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            slugFallbackRoot / "icons.pak",
            {
                gamedata::IconPakInput{"machines/electric-bender", "bender", {}, pngFallbackSlug, 1, 1},
            },
            &err)) << err;
    }

    IconSourceResolver resolver;
    const std::string primaryId = resolver.registerPackage({"", "gtnh", primaryRoot, primaryRoot / "icons"});
    resolver.setScannedPackages(std::vector<IconPackageDescriptor>{
        {primaryId, "gtnh", primaryRoot, primaryRoot / "icons"},
        {"", "other1", fallbackRoot, fallbackRoot / "icons"},
        {"", "other2", slugFallbackRoot, slugFallbackRoot / "icons"},
    });
    resolver.setFallbackSettings(IconFallbackSettings{true, {"other1", "other2"}});

    WorkerPakStreams streams;

    // 1a. Primary pak exact variant wins
    {
        IconRef ref{primaryId, IconKind::Machine, "macerator_lv", "Macerator", "macerator"};
        auto res = resolver.resolve(ref, streams);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->bytes, pngPrimaryVariantPak);
        EXPECT_FALSE(res->from_fallback);
        EXPECT_EQ(res->source_package_id, primaryId);
    }

    // 1b. Primary loose exact variant wins over primary pak base (full T8 order for ref.id before fallback_id)
    {
        IconRef ref{primaryId, IconKind::Machine, "macerator_mv", "Macerator", "macerator"};
        auto res = resolver.resolve(ref, streams);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->bytes, pngPrimaryVariantLoose);
        EXPECT_FALSE(res->from_fallback);
        EXPECT_EQ(res->source_package_id, primaryId);
    }

    // 2. Primary local base (fallback_id) wins over cross-pack exact variant AND has from_fallback == false!
    {
        IconRef ref{primaryId, IconKind::Machine, "macerator_hv", "Macerator", "macerator"};
        auto res = resolver.resolve(ref, streams);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->bytes, pngPrimaryBasePak);
        EXPECT_FALSE(res->from_fallback);
        EXPECT_EQ(res->source_package_id, primaryId);
    }

    // 3a. Missing both variant and base in primary -> cross-pack exact ref.id wins over cross-pack fallback_id
    {
        IconRef ref{primaryId, IconKind::Machine, "compressor_hv", "Compressor", "compressor"};
        auto res = resolver.resolve(ref, streams);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->bytes, pngFallbackVariant);
        EXPECT_TRUE(res->from_fallback);
    }

    // 3b. Missing variant everywhere -> cross-pack exact fallback_id wins
    {
        IconRef ref{primaryId, IconKind::Machine, "compressor_iv", "Compressor", "compressor"};
        auto res = resolver.resolve(ref, streams);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->bytes, pngFallbackBase);
        EXPECT_TRUE(res->from_fallback);
    }

    // 3c. Missing both exact ids everywhere -> cross-pack name_slug wins
    {
        IconRef ref{primaryId, IconKind::Machine, "gt_bender_hv", "Bender", "gt_bender"};
        auto res = resolver.resolve(ref, streams);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->bytes, pngFallbackSlug);
        EXPECT_TRUE(res->from_fallback);
    }

    // 4. IconLoader retains local fallback_id resolution across invalidateFallbackAndMissing()
    TextureHandle nextHandle = 900;
    std::vector<TextureHandle> freed;
    IconLoaderConfig cfg;
    cfg.loading_placeholder = 1;
    cfg.missing_placeholder = 2;
    cfg.auto_start_workers = false;
    cfg.decode_fn = [&](const IconRef& ref, uint64_t, size_t) {
        auto bytes = resolver.resolve(ref, streams);
        if (!bytes.has_value()) return DecodedIcon{};
        return makeDecodedPixel(bytes->bytes[0], bytes->from_fallback);
    };
    cfg.upload_fn = [&](const uint8_t*, int, int) { return nextHandle++; };
    cfg.free_fn = [&](TextureHandle h) { freed.push_back(h); };

    IconLoader loader(std::move(cfg));
    loader.beginFrame(1);

    IconRef localBaseRef{primaryId, IconKind::Machine, "macerator_hv", "Macerator", "macerator"};
    IconRef crossPackRef{primaryId, IconKind::Machine, "compressor_iv", "Compressor", "compressor"};
    EXPECT_EQ(loader.get(localBaseRef), 1u);
    EXPECT_EQ(loader.get(crossPackRef), 1u);
    EXPECT_TRUE(loader.stepWorkerOnce());
    EXPECT_TRUE(loader.stepWorkerOnce());

    loader.beginFrame(2);
    const TextureHandle hLocal = loader.get(localBaseRef);
    const TextureHandle hCross = loader.get(crossPackRef);
    EXPECT_GE(hLocal, 900u);
    EXPECT_GE(hCross, 900u);

    loader.beginFrame(5);
    loader.invalidateFallbackAndMissing();

    // Local base fallback is NOT evicted; cross-pack fallback IS invalidated.
    EXPECT_EQ(loader.get(localBaseRef), hLocal);
    EXPECT_EQ(loader.get(crossPackRef), 1u);
    EXPECT_NE(std::find(freed.begin(), freed.end(), hCross), freed.end());
    EXPECT_EQ(std::find(freed.begin(), freed.end(), hLocal), freed.end());
}

TEST(IconSourceResolverTest, RegisterPackageAndInvalidateReloadUpdatedIconsPak) {
    TempDirGuard tmp("pak_hot_reload");
    const auto pkgRoot = tmp.path() / "satisfactory" / "1.2.4.0";
    const auto pakPath = pkgRoot / "icons.pak";
    const auto pngIronV1 = makeTaggedPng1x1(10, 20, 30);
    const auto pngIronV2 = makeTaggedPng1x1(100, 150, 200);
    const auto pngSloop = makeTaggedPng1x1(160, 80, 240);

    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            pakPath,
            {
                gamedata::IconPakInput{"resources/iron", "iron", {}, pngIronV1, 1, 1},
            },
            &err)) << err;
    }

    IconSourceResolver resolver;
    const IconPackageDescriptor desc{"", "satisfactory", pkgRoot, pkgRoot / "icons"};
    bool sourcesChanged = true;
    const std::string pkgId = resolver.registerPackage(desc, &sourcesChanged);
    EXPECT_FALSE(sourcesChanged); // First registration, not a reload of an existing package

    WorkerPakStreams streams;
    auto iron1 = resolver.resolve({pkgId, IconKind::Resource, "iron", "Iron"}, streams);
    ASSERT_TRUE(iron1.has_value());
    EXPECT_EQ(iron1->bytes, pngIronV1);
    EXPECT_FALSE(resolver.resolve({pkgId, IconKind::Option, "sloops/1", ""}, streams).has_value());

    const uint64_t epochBefore = resolver.epoch();
    const uint64_t pakOpensBefore = resolver.pakOpenCount();

    // Re-registering with unchanged icons.pak does not invalidate or reopen the pak.
    bool unchangedFlag = true;
    EXPECT_EQ(resolver.registerPackage(desc, &unchangedFlag), pkgId);
    EXPECT_FALSE(unchangedFlag);
    EXPECT_EQ(resolver.epoch(), epochBefore);

    // Release open pak handles before rewriting icons.pak in place (on Windows,
    // std::filesystem::rename fails with Access Denied while an ifstream holds the target).
    streams.clear();

    // Repack icons.pak on disk with updated iron PNG and newly added option icon (different size).
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            pakPath,
            {
                gamedata::IconPakInput{"resources/iron", "iron", {}, pngIronV2, 1, 1},
                gamedata::IconPakInput{"options/sloops/1", "", {}, pngSloop, 1, 1},
            },
            &err)) << err;
    }

    bool reloadedFlag = false;
    EXPECT_EQ(resolver.registerPackage(desc, &reloadedFlag), pkgId);
    EXPECT_TRUE(reloadedFlag);
    EXPECT_GT(resolver.epoch(), epochBefore);

    auto iron2 = resolver.resolve({pkgId, IconKind::Resource, "iron", "Iron"}, streams);
    ASSERT_TRUE(iron2.has_value());
    EXPECT_EQ(iron2->bytes, pngIronV2);
    auto sloop1 = resolver.resolve({pkgId, IconKind::Option, "sloops/1", ""}, streams);
    ASSERT_TRUE(sloop1.has_value());
    EXPECT_EQ(sloop1->bytes, pngSloop);
    EXPECT_GT(resolver.pakOpenCount(), pakOpensBefore);

    // Explicit invalidatePackage() drops cached reader and forces stream reopen on next resolve.
    streams.clear();
    const auto pngIronV3 = makeTaggedPng1x1(250, 240, 230);
    {
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(
            pakPath,
            {
                gamedata::IconPakInput{"resources/iron", "iron", {}, pngIronV3, 1, 1},
                gamedata::IconPakInput{"options/sloops/1", "", {}, pngSloop, 1, 1},
            },
            &err)) << err;
    }
    const uint64_t epochBeforeInv = resolver.epoch();
    EXPECT_TRUE(resolver.invalidatePackage(pkgId));
    EXPECT_GT(resolver.epoch(), epochBeforeInv);

    auto iron3 = resolver.resolve({pkgId, IconKind::Resource, "iron", "Iron"}, streams);
    ASSERT_TRUE(iron3.has_value());
    EXPECT_EQ(iron3->bytes, pngIronV3);
}

TEST(IconSourceResolverTest, WorkerPakStreamsEvictsHandlesOnEpochChange) {
    TempDirGuard tmp("worker_pak_streams_epoch");
    const auto pakA = tmp.path() / "a" / "icons.pak";
    const auto pakB = tmp.path() / "b" / "icons.pak";
    const auto png = makeTaggedPng1x1(11, 22, 33);

    std::string err;
    ASSERT_TRUE(gamedata::IconPakWriter::write(
        pakA, {gamedata::IconPakInput{"resources/iron", "iron", {}, png, 1, 1}}, &err)) << err;
    ASSERT_TRUE(gamedata::IconPakWriter::write(
        pakB, {gamedata::IconPakInput{"resources/copper", "copper", {}, png, 1, 1}}, &err)) << err;

    WorkerPakStreams streams;
    EXPECT_NE(streams.getOrOpen(pakA, 1), nullptr);
    EXPECT_EQ(streams.epoch, 1u);
    EXPECT_EQ(streams.streams.size(), 1u);

    // Same epoch caches both streams.
    EXPECT_NE(streams.getOrOpen(pakB, 1), nullptr);
    EXPECT_EQ(streams.streams.size(), 2u);

    // Advancing epoch evicts prior handles before opening the requested pak.
    EXPECT_NE(streams.getOrOpen(pakB, 2), nullptr);
    EXPECT_EQ(streams.epoch, 2u);
    EXPECT_EQ(streams.streams.size(), 1u);
}

TEST(IconLoaderTest, WorkerIdleCallbackReleasesResourcesAfterDrain) {
    std::atomic<int> decodedCount{0};
    std::atomic<int> idleCount{0};
    std::mutex idleMutex;
    std::condition_variable idleCv;

    IconLoaderConfig cfg;
    cfg.worker_count = 1;
    cfg.auto_start_workers = true;
    cfg.loading_placeholder = 1;
    cfg.missing_placeholder = 2;
    cfg.decode_fn = [&](const IconRef&, uint64_t, size_t) {
        decodedCount.fetch_add(1, std::memory_order_relaxed);
        DecodedIcon out;
        out.found = true;
        out.width = 1;
        out.height = 1;
        out.rgba = {255, 255, 255, 255};
        return out;
    };
    cfg.on_worker_idle_fn = [&](size_t workerIndex) {
        EXPECT_EQ(workerIndex, 0u);
        {
            std::lock_guard<std::mutex> lock(idleMutex);
            idleCount.fetch_add(1, std::memory_order_release);
        }
        idleCv.notify_all();
    };
    TextureHandle nextHandle = 10;
    cfg.upload_fn = [&](const uint8_t*, int, int) { return nextHandle++; };
    cfg.free_fn = [](TextureHandle) {};

    IconLoader loader(std::move(cfg));
    loader.beginFrame(1);
    EXPECT_EQ(loader.get(IconRef{"pkg", IconKind::Resource, "iron", "Iron"}), 1u);

    {
        std::unique_lock<std::mutex> lock(idleMutex);
        ASSERT_TRUE(idleCv.wait_for(
            lock,
            std::chrono::seconds(5),
            [&]() { return idleCount.load(std::memory_order_acquire) >= 1; }));
    }
    EXPECT_EQ(decodedCount.load(std::memory_order_relaxed), 1);
    EXPECT_GE(idleCount.load(std::memory_order_acquire), 1);

    loader.shutdown();
}

TEST(IconFallbackSettingsTest, MergeRemovesDeletedPacksAndPreservesInstalledOrder) {
    GameDataPackage pSat;
    pSat.uuid = "satisfactory";
    pSat.gameName = "Satisfactory";
    GameDataPackage pMind;
    pMind.uuid = "mindustry";
    pMind.gameName = "Mindustry";
    GameDataPackage pDsp;
    pDsp.uuid = "dsp";
    pDsp.gameName = "Dyson Sphere Program";

    // "gtnh" and "factorio" were deleted from disk; "satisfactory" kept priority; "mindustry" & "dsp" appended in scan order.
    const std::vector<std::string> savedOrder = {"gtnh", "satisfactory", "factorio", "satisfactory"};
    const std::vector<GameDataPackage> scanned = {pMind, pSat, pDsp, pSat};

    const auto merged = mergeIconFallbackOrder(savedOrder, scanned);
    ASSERT_EQ(merged.size(), 3u);
    EXPECT_EQ(merged[0], "satisfactory");
    EXPECT_EQ(merged[1], "mindustry");
    EXPECT_EQ(merged[2], "dsp");
}

TEST(IconFallbackSettingsTest, SettingsManagerJsonRoundTrip) {
    const AppSettings orig = SettingsManager::instance().getSettings();
    const std::filesystem::path settingsPath =
        getExecutableDirectory().value_or(std::filesystem::current_path()) / "app_settings.json";
    std::optional<std::string> origFileContent;
    if (std::filesystem::exists(settingsPath)) {
        std::ifstream ifs(settingsPath, std::ios::binary);
        origFileContent = std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    }

    struct Cleanup {
        AppSettings origSettings;
        std::filesystem::path path;
        std::optional<std::string> origContent;
        ~Cleanup() {
            SettingsManager::instance().setSettings(origSettings);
            std::error_code ec;
            if (origContent.has_value()) {
                atomicWriteFile(path, *origContent);
            } else {
                std::filesystem::remove(path, ec);
            }
        }
    } guard{orig, settingsPath, origFileContent};

    AppSettings s = orig;
    s.iconFallback.enabled = true;
    s.iconFallback.order = {"gtnh", "factorio", "satisfactory"};
    SettingsManager::instance().setSettings(s);
    SettingsManager::instance().save();

    // Verify JSON structure matches §4.3 ("icon_fallback": { "enabled": ..., "order": [...] }).
    {
        std::ifstream ifs(settingsPath);
        ASSERT_TRUE(ifs.is_open());
        nlohmann::json j = nlohmann::json::parse(ifs);
        ASSERT_TRUE(j.contains("icon_fallback"));
        EXPECT_TRUE(j["icon_fallback"]["enabled"].get<bool>());
        EXPECT_EQ(j["icon_fallback"]["order"].get<std::vector<std::string>>(),
                  (std::vector<std::string>{"gtnh", "factorio", "satisfactory"}));
    }

    // Reset in-memory settings and reload from disk.
    AppSettings reset = orig;
    reset.iconFallback = {};
    SettingsManager::instance().setSettings(reset);
    SettingsManager::instance().load();

    const auto& loaded = SettingsManager::instance().getSettings().iconFallback;
    EXPECT_TRUE(loaded.enabled);
    EXPECT_EQ(loaded.order, (std::vector<std::string>{"gtnh", "factorio", "satisfactory"}));
}

// ============================================================================
// 3. RecipeSearchIndex & Synthetic 50k Picker Benchmark (§4.4, §4.5, §9)
// ============================================================================

TEST(RecipeSearchIndexTest, MatchesLegacyLinearFilterOnRealFixtures) {
    const std::vector<std::string> fixtures = {"satisfactory", "mindustry"};
    for (const auto& name : fixtures) {
        const std::filesystem::path dir = findTestDataDir(name);
        ASSERT_FALSE(dir.empty()) << "Could not locate frozen fixture in FP_TEST_DATA_DIR/" << name;

        gamedata::GamePackage pkg;
        gamedata::LoadReport report;
        ASSERT_TRUE(gamedata::loadGamePackage(dir, pkg, report)) << "Failed loading " << dir;
        ASSERT_FALSE(pkg.recipes.empty());

        const gamedata::RecipeSearchIndex index = gamedata::RecipeSearchIndex::build(pkg);
        EXPECT_EQ(index.recipeCount(), pkg.recipes.size());

        const std::vector<std::string> queries = {
            "", "iron", "IRON", "plate", "water", "smelt", "iron smelt", "copper", "zz_no_match_zz"
        };

        // Pick a couple of real resources for producing/consuming context parity checks.
        std::vector<std::string> sampleRes;
        for (size_t i = 0; i < std::min<size_t>(pkg.resources.size(), 5); ++i) {
            sampleRes.push_back(pkg.resources[i].id);
        }

        gamedata::RecipeSearchState state;
        for (const auto& q : queries) {
            state.reset();
            state.update(index, q, gamedata::RecipeSearchContextKind::All);
            EXPECT_EQ(state.results(),
                      referenceMultiFieldRecipeFilter(pkg, q, gamedata::RecipeSearchContextKind::All, ""))
                << "Fixture=" << name << " query=" << q;

            for (const auto& resId : sampleRes) {
                state.reset();
                state.update(index, q, gamedata::RecipeSearchContextKind::ProducingResource, resId);
                EXPECT_EQ(state.results(),
                          referenceMultiFieldRecipeFilter(pkg, q, gamedata::RecipeSearchContextKind::ProducingResource, resId))
                    << "Fixture=" << name << " Producing=" << resId << " query=" << q;

                state.reset();
                state.update(index, q, gamedata::RecipeSearchContextKind::ConsumingResource, resId);
                EXPECT_EQ(state.results(),
                          referenceMultiFieldRecipeFilter(pkg, q, gamedata::RecipeSearchContextKind::ConsumingResource, resId))
                    << "Fixture=" << name << " Consuming=" << resId << " query=" << q;
            }
        }
    }
}

TEST(RecipeSearchIndexTest, SeparatorPreventsCrossFieldFalseMatches) {
    gamedata::GamePackage pkg;
    gamedata::Resource r1;
    r1.id = "ore";
    r1.name = "Alpha";
    gamedata::Resource r2;
    r2.id = "ingot";
    r2.name = "Beta";
    pkg.resources = {r1, r2};
    pkg.resource_index["ore"] = 0;
    pkg.resource_index["ingot"] = 1;

    gamedata::Recipe rec;
    rec.id = "r0";
    rec.name = "Craft";
    gamedata::RecipePort inP;
    inP.dir = "in";
    inP.res = "ore";
    gamedata::RecipePort outP;
    outP.dir = "out";
    outP.res = "ingot";
    rec.in = {inP};
    rec.out = {outP};
    pkg.recipes = {rec};

    const auto index = gamedata::RecipeSearchIndex::build(pkg);
    EXPECT_TRUE(index.matchesLower(0, "craft"));
    EXPECT_TRUE(index.matchesLower(0, "alpha"));
    EXPECT_TRUE(index.matchesLower(0, "beta"));
    // Cross-boundary substrings must NOT match across separator NULs.
    EXPECT_FALSE(index.matchesLower(0, "ftal"));
    EXPECT_FALSE(index.matchesLower(0, "phabe"));
}

TEST(RecipeSearchIndexTest, IncrementalNarrowingAndContextLookup) {
    gamedata::GamePackage pkg;
    gamedata::Resource rIron;
    rIron.id = "iron";
    rIron.name = "Iron Ore";
    gamedata::Resource rPlate;
    rPlate.id = "plate";
    rPlate.name = "Iron Plate";
    gamedata::Resource rCopper;
    rCopper.id = "copper";
    rCopper.name = "Copper Ore";
    pkg.resources = {rIron, rPlate, rCopper};
    pkg.resource_index["iron"] = 0;
    pkg.resource_index["plate"] = 1;
    pkg.resource_index["copper"] = 2;

    auto makeRec = [](std::string id, std::string name, std::vector<std::string> ins, std::vector<std::string> outs) {
        gamedata::Recipe r;
        r.id = std::move(id);
        r.name = std::move(name);
        for (const auto& inId : ins) {
            gamedata::RecipePort p;
            p.dir = "in";
            p.res = inId;
            r.in.push_back(std::move(p));
        }
        for (const auto& outId : outs) {
            gamedata::RecipePort p;
            p.dir = "out";
            p.res = outId;
            r.out.push_back(std::move(p));
        }
        return r;
    };

    pkg.recipes.push_back(makeRec("r0", "Smelt Iron", {"iron", "iron"}, {"plate"})); // duplicate input port
    pkg.recipes.push_back(makeRec("r1", "Smelt Copper", {"copper"}, {"copper"}));
    pkg.recipes.push_back(makeRec("r2", "Press Iron Plate", {"iron"}, {"plate", "plate"})); // duplicate output port

    const auto index = gamedata::RecipeSearchIndex::build(pkg);

    // Context lookups are deduplicated and preserve package order.
    EXPECT_EQ(index.consuming("iron"), (std::vector<uint32_t>{0, 2}));
    EXPECT_EQ(index.producing("plate"), (std::vector<uint32_t>{0, 2}));
    EXPECT_EQ(index.consuming("copper"), (std::vector<uint32_t>{1}));
    EXPECT_TRUE(index.producing("nonexistent").empty());

    // Incremental narrowing check.
    gamedata::RecipeSearchState state;
    EXPECT_TRUE(state.update(index, "i"));
    EXPECT_FALSE(state.lastSearchWasIncremental());
    EXPECT_EQ(state.lastCandidateCount(), 3u);
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 2}));

    // Unchanged query returns false (no recompute).
    EXPECT_FALSE(state.update(index, "I"));

    // Extending query ("i" -> "iron p") narrows incrementally from 2 previous results.
    EXPECT_TRUE(state.update(index, "iron p"));
    EXPECT_TRUE(state.lastSearchWasIncremental());
    EXPECT_EQ(state.lastCandidateCount(), 2u);
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 2}));

    // Extending further ("iron p" -> "press iron p") narrows again.
    EXPECT_TRUE(state.update(index, "press iron p"));
    EXPECT_TRUE(state.lastSearchWasIncremental());
    EXPECT_EQ(state.lastCandidateCount(), 2u);
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{2}));

    // Backspace ("press iron p" -> "smelt") resets to full scan.
    EXPECT_TRUE(state.update(index, "smelt"));
    EXPECT_FALSE(state.lastSearchWasIncremental());
    EXPECT_EQ(state.lastCandidateCount(), 3u);
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 1}));

    // Context switch resets to direct context candidate list.
    EXPECT_TRUE(state.update(index, "smelt", gamedata::RecipeSearchContextKind::ProducingResource, "plate"));
    EXPECT_FALSE(state.lastSearchWasIncremental());
    EXPECT_EQ(state.lastCandidateCount(), 2u);
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
}

TEST(RecipeSearchIndexTest, Synthetic50kPickerBenchmark) {
    TempDirGuard tmp("synthetic_50k_picker");
    test_helpers::SyntheticPackageConfig cfg;
    cfg.recipe_count = 50000;
    cfg.resource_count = 3500;
    cfg.machine_count = 200;

    const auto gen = test_helpers::writeSyntheticPackage(tmp.path(), cfg);
    ASSERT_TRUE(gen.ok) << gen.error;

    // Append a realistic recipe_picker shard to the 50k synthetic package to exercise
    // lazy-cached filters, custom sorts, and visible-row-only row_meta at GTNH scale.
    {
        const std::string pickerShard = R"JSON({
          "recipe_picker": {
            "tabs": { "by": "machine" },
            "filters": [
              { "id": "max_tier", "label": "Max Tier", "type": "enum", "option_set": "gt_tiers",
                "allow_none": true, "match": "recipe.eut <= option.v" }
            ],
            "row_meta": [
              { "label": "EU/t", "expr": "recipe.eut", "format": "%.0f EU/t", "visible_if": "recipe.eut > 0" }
            ],
            "sorts": [
              { "id": "eut", "label": "EU/t", "expr": "recipe.eut" }
            ]
          }
        })JSON";
        std::string err;
        ASSERT_TRUE(atomicWriteFile(tmp.path() / "picker_ui.json", pickerShard, &err)) << err;
        std::ifstream mfIn(tmp.path() / "game.json");
        std::string mfText((std::istreambuf_iterator<char>(mfIn)), std::istreambuf_iterator<char>());
        mfIn.close();
        const std::string needle = "\"include\": [\"resources.json\", \"machines.json\", \"recipes/\"]";
        const size_t pos = mfText.find(needle);
        ASSERT_NE(pos, std::string::npos);
        mfText.replace(pos, needle.size(),
                       "\"include\": [\"resources.json\", \"machines.json\", \"recipes/\", \"picker_ui.json\"]");
        ASSERT_TRUE(atomicWriteFile(tmp.path() / "game.json", mfText, &err)) << err;
    }

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackage(tmp.path(), pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);
    ASSERT_EQ(pkg.recipes.size(), 50000u);
    ASSERT_TRUE(pkg.recipe_picker.is_present);

    auto msSince = [](std::chrono::steady_clock::time_point t0) {
        return std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
    };

    const auto tBuild = std::chrono::steady_clock::now();
    const gamedata::RecipeSearchIndex index = gamedata::RecipeSearchIndex::build(pkg);
    const double buildMs = msSince(tBuild);

    gamedata::RecipeSearchState state;
    const gamedata::ResolvedGlobals globals = gamedata::resolveProjectGlobals(pkg, {});

    // Structural complexity invariant (§7.3): 0 row_meta, filter, or sort evals at index build time.
    EXPECT_EQ(state.stats().row_meta_evaluations, 0u);
    EXPECT_EQ(state.stats().filter_eval_runs, 0u);
    EXPECT_EQ(state.stats().sort_eval_runs, 0u);

    // 1. Cold full-index multi-token filter ("iron plate")
    const auto tCold = std::chrono::steady_clock::now();
    gamedata::RecipePickerRequest req;
    req.raw_query = "iron";
    req.globals = &globals;
    req.globals_revision = 1;
    state.update(pkg, index, req);
    const double coldFilterMs = msSince(tCold);
    const size_t ironMatches = state.results().size();
    EXPECT_GT(ironMatches, 0u);
    EXPECT_FALSE(state.lastSearchWasIncremental());
    EXPECT_EQ(state.stats().row_meta_evaluations, 0u);
    EXPECT_EQ(state.tabCounts().size(), 200u);

    // 2. Incremental multi-token narrowing ("iron" -> "iron plate" -> "iron plate m:machine")
    const auto tInc1 = std::chrono::steady_clock::now();
    req.raw_query = "iron plate";
    state.update(pkg, index, req);
    const double inc1Ms = msSince(tInc1);
    const size_t ironPlateMatches = state.results().size();
    EXPECT_TRUE(state.lastSearchWasIncremental());
    EXPECT_GT(ironPlateMatches, 0u);

    const auto tInc2 = std::chrono::steady_clock::now();
    req.raw_query = "iron plate m:mach-010";
    state.update(pkg, index, req);
    const double inc2Ms = msSince(tInc2);
    const size_t ironPlateMachMatches = state.results().size();
    EXPECT_TRUE(state.lastSearchWasIncremental());
    EXPECT_LE(ironPlateMachMatches, ironPlateMatches);

    // 3. Machine tab switch (Stage A skipped completely!)
    req.raw_query = "iron";
    state.update(pkg, index, req);
    const auto tTab = std::chrono::steady_clock::now();
    req.active_tab_index = 0;
    state.update(pkg, index, req);
    const double tabSwitchMs = msSince(tTab);
    EXPECT_EQ(state.results().size(), state.tabCounts()[0]);

    // 4. Lazy-cached enum filter (fast-path recipe.eut <= option.v) + custom sort (eut)
    req.raw_query = "";
    req.active_tab_index = -1;
    req.enum_filters["max_tier"] = "mv";
    const auto tFilterCold = std::chrono::steady_clock::now();
    state.update(pkg, index, req);
    const double enumFilterColdMs = msSince(tFilterCold);
    EXPECT_EQ(state.stats().filter_eval_runs, 1u);
    EXPECT_GE(state.stats().fast_path_runs, 1u);
    EXPECT_EQ(state.stats().fallback_eval_runs, 0u);
    EXPECT_EQ(state.results().size(), 37500u); // eut in {16, 30, 120} <= 128 -> 3/4 of 50,000

    // Re-query with same active filter -> 0 additional filter evals!
    req.raw_query = "copper";
    const auto tFilterWarm = std::chrono::steady_clock::now();
    state.update(pkg, index, req);
    const double enumFilterWarmMs = msSince(tFilterWarm);
    EXPECT_EQ(state.stats().filter_eval_runs, 1u);

    // Custom sort (eut)
    req.sort_kind = gamedata::RecipePickerSortKind::Custom;
    req.custom_sort_index = 0;
    const auto tSort = std::chrono::steady_clock::now();
    state.update(pkg, index, req);
    const double sortColdMs = msSince(tSort);
    EXPECT_EQ(state.stats().sort_eval_runs, 1u);

    // 5. Visible-row-only row_meta evaluation (15 visible rows out of 50,000!)
    EXPECT_EQ(state.stats().row_meta_evaluations, 0u);
    const size_t visibleSlice = std::min<size_t>(15u, state.results().size());
    for (size_t i = 0; i < visibleSlice; ++i) {
        const auto& meta = state.evaluateVisibleRowMeta(pkg, state.results()[i], &globals, 1);
        EXPECT_EQ(meta.size(), 1u);
    }
    EXPECT_EQ(state.stats().row_meta_evaluations, visibleSlice);
    // Idle frame over same visible rows -> 0 extra evaluations!
    for (size_t i = 0; i < visibleSlice; ++i) {
        (void)state.evaluateVisibleRowMeta(pkg, state.results()[i], &globals, 1);
    }
    EXPECT_EQ(state.stats().row_meta_evaluations, visibleSlice);

    // 6. Port-drag context filter (direct producing lookup + substring filter)
    const auto tCtx = std::chrono::steady_clock::now();
    state.update(index, "process", gamedata::RecipeSearchContextKind::ProducingResource, "res-0001");
    const double ctxFilterMs = msSince(tCtx);
    const size_t ctxMatches = state.results().size();
    EXPECT_GT(ctxMatches, 0u);

    // Log timings & record properties (§7.3: non-flaky in CI, strict gate behind FP_STRICT_PERF=1)
    RecordProperty("recipes", static_cast<int>(pkg.recipes.size()));
    RecordProperty("index_build_ms", std::to_string(buildMs));
    RecordProperty("cold_filter_iron_ms", std::to_string(coldFilterMs));
    RecordProperty("incremental_filter_iron_plate_ms", std::to_string(inc1Ms));
    RecordProperty("incremental_filter_prefixed_ms", std::to_string(inc2Ms));
    RecordProperty("tab_switch_ms", std::to_string(tabSwitchMs));
    RecordProperty("enum_filter_cold_ms", std::to_string(enumFilterColdMs));
    RecordProperty("enum_filter_warm_ms", std::to_string(enumFilterWarmMs));
    RecordProperty("sort_eut_cold_ms", std::to_string(sortColdMs));
    RecordProperty("context_filter_producing_ms", std::to_string(ctxFilterMs));

    LOG(INFO) << "[Synthetic50kPickerBenchmark] recipes=" << pkg.recipes.size()
              << " build=" << buildMs << " ms"
              << " | cold('iron')=" << coldFilterMs << " ms (" << ironMatches << " matches)"
              << " | inc('iron plate')=" << inc1Ms << " ms (" << ironPlateMatches << " matches)"
              << " | inc('iron plate m:mach-010')=" << inc2Ms << " ms (" << ironPlateMachMatches << " matches)"
              << " | tabSwitch=" << tabSwitchMs << " ms"
              << " | enumCold=" << enumFilterColdMs << " ms | enumWarm=" << enumFilterWarmMs << " ms"
              << " | sortEut=" << sortColdMs << " ms"
              << " | ctx=" << ctxFilterMs << " ms (" << ctxMatches << " matches)";

    // Generous catastrophic-regression guard in normal ctest
    EXPECT_LT(coldFilterMs, 500.0);
    EXPECT_LT(enumFilterColdMs, 500.0);

    // Opt-in strict target budget (§7.3)
    if (const char* strictEnv = std::getenv("FP_STRICT_PERF");
        strictEnv != nullptr && std::string_view(strictEnv) == "1") {
        EXPECT_LT(inc1Ms, 5.0);
        EXPECT_LT(inc2Ms, 5.0);
        EXPECT_LT(tabSwitchMs, 5.0);
        EXPECT_LT(ctxFilterMs, 5.0);
    }
}

TEST(RecipeSearchIndexTest, VisibilityFilterUpdatesOnRevisionAndRespectsContext) {
    gamedata::GamePackage pkg;
    auto addRes = [&](const std::string& id, const std::string& name) {
        gamedata::Resource r;
        r.id = id;
        r.name = name;
        pkg.resource_index[id] = pkg.resources.size();
        pkg.resources.push_back(std::move(r));
    };
    addRes("ore", "Iron Ore");
    addRes("plate", "Iron Plate");

    auto makeRec = [](const std::string& id, const std::string& name,
                      const std::vector<std::string>& ins,
                      const std::vector<std::string>& outs) {
        gamedata::Recipe r;
        r.id = id;
        r.name = name;
        for (const auto& s : ins) {
            gamedata::RecipePort p;
            p.dir = "in";
            p.res = s;
            r.in.push_back(std::move(p));
        }
        for (const auto& s : outs) {
            gamedata::RecipePort p;
            p.dir = "out";
            p.res = s;
            r.out.push_back(std::move(p));
        }
        return r;
    };
    pkg.recipes.push_back(makeRec("r0", "Smelt Iron", {"ore"}, {"plate"}));
    pkg.recipes.push_back(makeRec("r1", "Debug Source Iron", {}, {"plate"}));

    const auto index = gamedata::RecipeSearchIndex::build(pkg);

    gamedata::EntityVisibility vis;
    vis.all_visible = false;
    vis.revision = 1;
    vis.recipe_visible = {1, 0};

    gamedata::RecipeSearchState state;
    // Empty query with visibility hides r1
    EXPECT_TRUE(state.update(index, "", gamedata::RecipeSearchContextKind::All, {}, &vis));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
    // Same revision + same query -> no recompute
    EXPECT_FALSE(state.update(index, "", gamedata::RecipeSearchContextKind::All, {}, &vis));

    // Port-drag context also excludes hidden recipe r1
    EXPECT_TRUE(state.update(index, "", gamedata::RecipeSearchContextKind::ProducingResource, "plate", &vis));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));

    // Toggling visibility (new revision) invalidates cache and reveals r1
    vis.revision = 2;
    vis.recipe_visible = {1, 1};
    EXPECT_TRUE(state.update(index, "", gamedata::RecipeSearchContextKind::ProducingResource, "plate", &vis));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 1}));

    // Incremental narrowing stays consistent within the same visibility revision
    EXPECT_TRUE(state.update(index, "iron", gamedata::RecipeSearchContextKind::All, {}, &vis));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 1}));
    EXPECT_TRUE(state.update(index, "debug", gamedata::RecipeSearchContextKind::All, {}, &vis));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1}));

    // Hiding r1 again drops it even for an unchanged query string
    vis.revision = 3;
    vis.recipe_visible = {1, 0};
    EXPECT_TRUE(state.update(index, "debug", gamedata::RecipeSearchContextKind::All, {}, &vis));
    EXPECT_TRUE(state.results().empty());
}

TEST(RecipeSearchIndexTest, MultiTokenFieldPrefixesQuotedAndQuickScope) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "picker-query-test", "name": "Picker Query Test" },
      "units": { "recipe_time": "tick", "ticks_per_second": 20, "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",  "display_scale": 1 },
        "fluid": { "label": "Fluid", "display_unit": "L", "display_scale": 1 }
      },
      "resources": [
        { "id": "ethylene", "name": "Ethylene", "kind": "fluid" },
        { "id": "oxygen", "name": "Oxygen", "kind": "fluid" },
        { "id": "polyethylene", "name": "Molten Polyethylene", "kind": "fluid" },
        { "id": "iron-ore", "name": "Iron Ore", "kind": "item" },
        { "id": "iron-dust", "name": "Iron Dust", "kind": "item" },
        { "id": "circuit-1", "name": "Programmed Circuit #1", "kind": "item" },
        { "id": "circuit-2", "name": "Programmed Circuit #2", "kind": "item" }
      ],
      "machines": [
        { "id": "chem-reactor", "name": "Chemical Reactor", "categories": ["petrochem"] },
        { "id": "macerator", "name": "Macerator", "categories": ["crushing"] }
      ],
      "recipes": [
        {
          "id": "make-poly",
          "name": "Polymerize Ethylene",
          "category": "petrochem",
          "time": 160,
          "in": [["ethylene", 144], ["oxygen", 1000]],
          "out": [["polyethylene", 144]],
          "setup": [["circuit-1", 1]]
        },
        {
          "id": "crush-iron",
          "name": "Crush Iron Ore",
          "category": "crushing",
          "time": 40,
          "in": [["iron-ore", 1]],
          "out": [["iron-dust", 2]],
          "setup": [["circuit-2", 1]]
        },
        {
          "id": "oxidize-iron",
          "name": "Oxidize Iron",
          "category": "petrochem",
          "time": 80,
          "in": [["iron-dust", 1], ["oxygen", 500]],
          "out": [["iron-ore", 1]],
          "setup": [["circuit-1", 1]]
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    const auto index = gamedata::RecipeSearchIndex::build(pkg);
    gamedata::RecipeSearchState state;

    // Multi-token AND across fields: "poly" (output/name) + "eth" (input/name) + "chem" (machine/cat)
    gamedata::RecipePickerRequest req;
    req.raw_query = "poly eth chem";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));

    // Explicit prefixes: in:, out:, m:, cat:, setup:, name:
    // Relevance tie-breaker ranks shorter recipe names first ("Oxidize Iron" < "Crush Iron Ore" < "Polymerize Ethylene").
    req.raw_query = "in:oxygen";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{2, 0}));

    req.raw_query = "out:iron";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{2, 1}));

    req.raw_query = "in:\"iron ore\"";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1}));

    req.raw_query = "m:\"chemical reactor\" setup:circuit-1";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{2, 0}));

    req.raw_query = "cat:crushing";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1}));

    req.raw_query = "setup:#2";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1}));

    // Incomplete trailing prefix ("in:") is ignored cleanly so list doesn't drop to 0 while typing.
    req.raw_query = "in:";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 1, 2}));

    // Quick scope restricts unprefixed tokens while explicit prefixes override quick scope.
    req.raw_query = "iron";
    req.quick_scope = gamedata::RecipeSearchScope::Input;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{2, 1}));

    req.raw_query = "macerator";
    req.quick_scope = gamedata::RecipeSearchScope::Machine;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1}));

    // Explicit out: prefix overrides quick_scope = Machine
    req.raw_query = "out:polyethylene";
    req.quick_scope = gamedata::RecipeSearchScope::Machine;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
}

TEST(RecipeSearchIndexTest, MachineCategoryAndCustomTabCountsAndLazyCaching) {
    // 1. Machine tabs + live pre-tab counts preserved when selecting a tab
    const std::string machineManifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "picker-tabs-mach", "name": "Picker Tabs Mach" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore", "name": "Ore" },
        { "id": "ingot", "name": "Ingot" },
        { "id": "plate", "name": "Plate" }
      ],
      "machines": [
        { "id": "smelter", "name": "Smelter", "categories": ["smelt"] },
        { "id": "bender",  "name": "Bender",  "categories": ["bend"] },
        { "id": "multi",   "name": "Multi",   "categories": ["smelt", "bend"] }
      ],
      "recipes": [
        { "id": "r0", "name": "Smelt Ore",   "category": "smelt", "time": 2, "in": [["ore", 1]],   "out": [["ingot", 1]] },
        { "id": "r1", "name": "Bend Ingot",  "category": "bend",  "time": 1, "in": [["ingot", 1]], "out": [["plate", 1]] },
        { "id": "r2", "name": "Bend Heavy",  "category": "bend",  "time": 4, "in": [["ingot", 2]], "out": [["plate", 1]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(machineManifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);
    const auto index = gamedata::RecipeSearchIndex::build(pkg);
    EXPECT_EQ(index.byMachine("smelter"), (std::vector<uint32_t>{0}));
    EXPECT_EQ(index.byMachine("bender"), (std::vector<uint32_t>{1, 2}));
    EXPECT_EQ(index.byMachine("multi"), (std::vector<uint32_t>{0, 1, 2}));
    EXPECT_EQ(index.byCategory("bend"), (std::vector<uint32_t>{1, 2}));

    gamedata::RecipeSearchState state;
    gamedata::RecipePickerRequest req;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_TRUE(state.hasTabs());
    EXPECT_EQ(state.effectiveTabMode(), gamedata::RecipePickerTabMode::ByMachine);
    EXPECT_EQ(state.tabCounts(), (std::vector<size_t>{1, 2, 3}));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 1, 2}));

    // Selecting Smelter tab (0) filters results to {0} while preserving live pre-tab counts for all tabs!
    req.active_tab_index = 0;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
    EXPECT_EQ(state.tabCounts(), (std::vector<size_t>{1, 2, 3}));

    // Filtering by query "bend" updates counts to {0, 2, 2} (Smelter drops to 0).
    req.raw_query = "bend";
    req.active_tab_index = -1;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.tabCounts(), (std::vector<size_t>{0, 2, 2}));

    // 2. Custom tabs with global dependency -> lazy evaluated and invalidated only on globals change
    const std::string customManifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "picker-tabs-custom", "name": "Picker Tabs Custom" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "attributes": { "recipe": { "eut": { "type": "number", "default": 30 } } },
      "globals": { "tier_cap": { "type": "number", "default": 128 } },
      "resources": [{ "id": "a", "name": "A" }],
      "machines": [{ "id": "m", "name": "M", "categories": ["c"] }],
      "recipes": [
        { "id": "r0", "name": "Low",  "category": "c", "time": 1, "attrs": { "eut": 30 },  "out": [["a", 1]] },
        { "id": "r1", "name": "Mid",  "category": "c", "time": 1, "attrs": { "eut": 120 }, "out": [["a", 1]] },
        { "id": "r2", "name": "High", "category": "c", "time": 1, "attrs": { "eut": 480 }, "out": [["a", 1]] }
      ],
      "recipe_picker": {
        "tabs": {
          "custom": [
            { "id": "static-hi", "label": "High Static", "match": "recipe.eut >= 100" },
            { "id": "in-cap",    "label": "Within Cap",  "match": "recipe.eut <= global.tier_cap" }
          ]
        }
      }
    })JSON";

    gamedata::GamePackage cPkg;
    gamedata::LoadReport cRep;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(customManifest, {}, cPkg, cRep))
        << (cRep.errors.empty() ? "" : cRep.errors.front().formatted);
    const auto cIdx = gamedata::RecipeSearchIndex::build(cPkg);
    gamedata::RecipeSearchState cState;
    EXPECT_EQ(cState.stats().custom_tab_eval_runs, 0u);

    auto g1 = gamedata::resolveProjectGlobals(cPkg, {{"tier_cap", gamedata::ParamValue(128.0)}});
    gamedata::RecipePickerRequest cReq;
    cReq.globals = &g1;
    cReq.globals_revision = 1;
    EXPECT_TRUE(cState.update(cPkg, cIdx, cReq));
    EXPECT_EQ(cState.effectiveTabMode(), gamedata::RecipePickerTabMode::Custom);
    EXPECT_EQ(cState.tabCounts(), (std::vector<size_t>{2, 2}));
    EXPECT_EQ(cState.stats().custom_tab_eval_runs, 2u);
    EXPECT_EQ(cState.stats().fast_path_runs, 2u);

    // Switching tabs does NOT re-evaluate custom tab predicates.
    cReq.active_tab_index = 1;
    EXPECT_TRUE(cState.update(cPkg, cIdx, cReq));
    EXPECT_EQ(cState.results(), (std::vector<uint32_t>{0, 1}));
    EXPECT_EQ(cState.stats().custom_tab_eval_runs, 2u);

    // Changing global tier_cap to 512 invalidates ONLY the global-dependent tab ("in-cap"), not "static-hi"!
    auto g2 = gamedata::resolveProjectGlobals(cPkg, {{"tier_cap", gamedata::ParamValue(512.0)}});
    cReq.globals = &g2;
    cReq.globals_revision = 2;
    EXPECT_TRUE(cState.update(cPkg, cIdx, cReq));
    EXPECT_EQ(cState.tabCounts(), (std::vector<size_t>{2, 3}));
    EXPECT_EQ(cState.results(), (std::vector<uint32_t>{0, 1, 2}));
    EXPECT_EQ(cState.stats().custom_tab_eval_runs, 3u); // Only 1 tab re-evaluated!
}

TEST(RecipeSearchIndexTest, LazyFiltersSortsFastPathFallbackAndRowMetaVisibility) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "picker-filters-sorts", "name": "Picker Filters & Sorts" },
      "units": { "recipe_time": "tick", "ticks_per_second": 20, "default_rate": "s" },
      "attributes": {
        "recipe": {
          "eut": { "type": "number", "default": 30 },
          "coil_heat": { "type": "number", "default": 0 },
          "cleanroom": { "type": "bool", "default": false }
        }
      },
      "globals": {
        "eut_mult": { "type": "number", "default": 1 }
      },
      "option_sets": {
        "tiers": {
          "attrs": { "v": { "type": "number", "default": 0 } },
          "options": [
            { "key": "lv", "label": "LV", "attrs": { "v": 32 } },
            { "key": "mv", "label": "MV", "attrs": { "v": 128 } },
            { "key": "hv", "label": "HV", "attrs": { "v": 512 } }
          ]
        }
      },
      "resources": [
        { "id": "ore", "name": "Ore" },
        { "id": "dust", "name": "Dust" }
      ],
      "machines": [
        { "id": "mac", "name": "Macerator", "categories": ["mac"] }
      ],
      "recipes": [
        { "id": "r0", "name": "Item 10", "category": "mac", "time": 100,
          "attrs": { "eut": 120, "coil_heat": 1800, "cleanroom": true },
          "in": [["ore", 2]], "out": [["dust", 1]] },
        { "id": "r1", "name": "Item 2",  "category": "mac", "time": 40,
          "attrs": { "eut": 30, "coil_heat": 0, "cleanroom": false },
          "in": [["ore", 1]], "out": [["dust", 1]] },
        { "id": "r2", "name": "Item 1",  "category": "mac", "time": 200,
          "attrs": { "eut": 480, "coil_heat": 2700, "cleanroom": true },
          "in": [["ore", 1], ["dust", 1]], "out": [["dust", 3]] }
      ],
      "recipe_picker": {
        "filters": [
          { "id": "max_tier",  "label": "Max Tier",  "type": "enum",     "option_set": "tiers", "allow_none": true, "match": "recipe.eut <= option.v" },
          { "id": "cleanroom", "label": "Cleanroom", "type": "tristate", "match": "recipe.cleanroom" },
          { "id": "heat",      "label": "Heat",      "type": "range",    "unit": "K", "match": "recipe.coil_heat" },
          { "id": "scaled",    "label": "Scaled",    "type": "tristate", "match": "max(1, recipe.eut * global.eut_mult) >= 100" }
        ],
        "row_meta": [
          { "label": "EU/t", "expr": "recipe.eut", "format": "%.0f EU/t", "visible_if": "recipe.eut > 0" },
          { "label": "Heat", "expr": "recipe.coil_heat", "format": "%.0fK", "visible_if": "recipe.coil_heat > 0" }
        ],
        "sorts": [
          { "id": "eut", "label": "EU/t", "expr": "recipe.eut" }
        ]
      }
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);
    const auto index = gamedata::RecipeSearchIndex::build(pkg);

    gamedata::RecipeSearchState state;
    auto g1 = gamedata::resolveProjectGlobals(pkg, {{"eut_mult", gamedata::ParamValue(1.0)}});

    // 1. Default update: 0 filter evals, 0 sort evals, 0 row_meta evals!
    gamedata::RecipePickerRequest req;
    req.globals = &g1;
    req.globals_revision = 1;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 1, 2}));
    EXPECT_EQ(state.stats().filter_eval_runs, 0u);
    EXPECT_EQ(state.stats().sort_eval_runs, 0u);
    EXPECT_EQ(state.stats().row_meta_evaluations, 0u);

    // 2. Enum filter ("mv": <= 128) -> fast path, 1 eval run
    req.enum_filters["max_tier"] = "mv";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 1}));
    EXPECT_EQ(state.stats().filter_eval_runs, 1u);
    EXPECT_EQ(state.stats().fast_path_runs, 1u);

    // 3. Tristate filter ("cleanroom" Yes -> No) -> evaluates ONCE, switching Yes->No reuses cache!
    req.tristate_filters["cleanroom"] = gamedata::RecipePickerTristate::Yes;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
    EXPECT_EQ(state.stats().filter_eval_runs, 2u);
    EXPECT_EQ(state.stats().fast_path_runs, 2u);

    req.tristate_filters["cleanroom"] = gamedata::RecipePickerTristate::No;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1}));
    EXPECT_EQ(state.stats().filter_eval_runs, 2u); // Cached!

    // 4. Range filter ("heat": 1000..2000 -> 1500..3000) -> evaluates ONCE!
    req.enum_filters.clear();
    req.tristate_filters.clear();
    req.range_filters["heat"] = gamedata::RecipePickerRangeValue{1000.0, 2000.0};
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
    EXPECT_EQ(state.stats().filter_eval_runs, 3u);
    EXPECT_EQ(state.stats().fast_path_runs, 3u);

    req.range_filters["heat"] = gamedata::RecipePickerRangeValue{1500.0, 3000.0};
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 2}));
    EXPECT_EQ(state.stats().filter_eval_runs, 3u); // Cached!

    // 5. Fallback general expression referencing global.eut_mult (max(...) uses fallback path)
    req.range_filters.clear();
    req.tristate_filters["scaled"] = gamedata::RecipePickerTristate::Yes;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 2}));
    EXPECT_EQ(state.stats().fallback_eval_runs, 1u);

    auto g2 = gamedata::resolveProjectGlobals(pkg, {{"eut_mult", gamedata::ParamValue(4.0)}});
    req.globals = &g2;
    req.globals_revision = 2;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 1, 2})); // 30*4 = 120 >= 100!
    EXPECT_EQ(state.stats().fallback_eval_runs, 2u);

    // 6. Built-in & Custom Sorts (Name natural sort, CraftTime, Inputs, Custom EU/t)
    req.tristate_filters.clear();
    req.sort_kind = gamedata::RecipePickerSortKind::Name;
    req.sort_descending = false;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{2, 1, 0})); // Item 1, Item 2, Item 10

    req.sort_descending = true;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 1, 2}));

    req.sort_kind = gamedata::RecipePickerSortKind::CraftTime;
    req.sort_descending = false;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1, 0, 2})); // 40t, 100t, 200t

    req.sort_kind = gamedata::RecipePickerSortKind::Inputs;
    req.sort_descending = false;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1, 0, 2})); // 1(amt1), 1(amt2), 2 inputs

    req.sort_kind = gamedata::RecipePickerSortKind::Custom;
    req.custom_sort_index = 0;
    req.sort_descending = true;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{2, 0, 1})); // 480, 120, 30
    EXPECT_EQ(state.stats().sort_eval_runs, 1u);

    // 7. Visible-row-only row_meta evaluation
    EXPECT_EQ(state.stats().row_meta_evaluations, 0u);
    const auto& m0 = state.evaluateVisibleRowMeta(pkg, 0, &g2, 2);
    ASSERT_EQ(m0.size(), 2u);
    EXPECT_EQ(m0[0].text, "120 EU/t");
    EXPECT_EQ(m0[1].text, "1800K");
    EXPECT_EQ(state.stats().row_meta_evaluations, 1u);
    // Repeat call for same row + revision hits cache -> 0 new evals
    (void)state.evaluateVisibleRowMeta(pkg, 0, &g2, 2);
    EXPECT_EQ(state.stats().row_meta_evaluations, 1u);
}

TEST(RecipeSearchIndexTest, PurePerCraftFormattingAndHighlightNavigation) {
    gamedata::GamePackage pkg;
    pkg.units.recipe_time = gamedata::RecipeTimeUnit::Ticks;
    pkg.units.ticks_per_second = 20.0;
    gamedata::ResourceKindDef fluidKind;
    fluidKind.id = "fluid";
    fluidKind.display_unit = "L";
    fluidKind.display_scale = 1.0;
    pkg.resource_kind_index["fluid"] = 0;
    pkg.resource_kinds.push_back(fluidKind);

    gamedata::Resource water;
    water.id = "water";
    water.name = "Water";
    water.kind = "fluid";
    pkg.resource_index["water"] = 0;
    pkg.resources.push_back(water);

    gamedata::Recipe rec;
    rec.id = "r0";
    rec.time_raw = 50.0;
    rec.time_seconds = 2.5;

    gamedata::RecipePort pFluid;
    pFluid.res = "water";
    pFluid.amount = 144.0;
    EXPECT_EQ(gamedata::formatRecipePortAmount(pkg, pFluid), "144L");
    EXPECT_EQ(gamedata::formatRecipeCraftTime(pkg, rec), "2.5s (50t)");

    pkg.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    EXPECT_EQ(gamedata::formatRecipeCraftTime(pkg, rec), "2.5s");

    EXPECT_EQ(gamedata::stepRecipePickerHighlight(0, 0, 1), 0);
    EXPECT_EQ(gamedata::stepRecipePickerHighlight(0, 5, -1), 0);
    EXPECT_EQ(gamedata::stepRecipePickerHighlight(0, 5, 1), 1);
    EXPECT_EQ(gamedata::stepRecipePickerHighlight(3, 5, 10), 4);
    EXPECT_EQ(gamedata::stepRecipePickerHighlight(4, 5, -10), 0);
}

TEST(RecipeSearchIndexTest, PinContextQuantitySortingAndTieBreaking) {
    gamedata::GamePackage pkg;
    auto addRes = [&](const std::string& id, const std::string& name) {
        gamedata::Resource r;
        r.id = id;
        r.name = name;
        pkg.resource_index[id] = pkg.resources.size();
        pkg.resources.push_back(std::move(r));
    };
    addRes("naphtha", "Naphtha");
    addRes("oil", "Crude Oil");
    addRes("gas", "Refinery Gas");

    auto addRecipe = [&](const std::string& id,
                         const std::string& name,
                         std::vector<std::tuple<std::string, double, double>> ins,
                         std::vector<std::tuple<std::string, double, double>> outs) {
        gamedata::Recipe rec;
        rec.id = id;
        rec.name = name;
        rec.time_seconds = 2.0;
        for (size_t i = 0; i < ins.size(); ++i) {
            gamedata::RecipePort p;
            p.dir = "in";
            p.index = i;
            p.res = std::get<0>(ins[i]);
            p.amount = std::get<1>(ins[i]);
            p.chance = std::get<2>(ins[i]);
            rec.in.push_back(std::move(p));
        }
        for (size_t i = 0; i < outs.size(); ++i) {
            gamedata::RecipePort p;
            p.dir = "out";
            p.index = i;
            p.res = std::get<0>(outs[i]);
            p.amount = std::get<1>(outs[i]);
            p.chance = std::get<2>(outs[i]);
            rec.out.push_back(std::move(p));
        }
        pkg.recipe_index[id] = pkg.recipes.size();
        pkg.recipes.push_back(std::move(rec));
    };

    // 0: small guaranteed yield (500)
    addRecipe("r_small", "Small Naphtha", {{"oil", 1000.0, 1.0}}, {{"naphtha", 500.0, 1.0}});
    // 1: highest yield via distillation (4000)
    addRecipe("r_distill", "Distillation Oil", {{"oil", 2000.0, 1.0}}, {{"naphtha", 4000.0, 1.0}, {"gas", 200.0, 1.0}});
    // 2: split multi-port output (1200 + 800 = 2000)
    addRecipe("r_split", "Split Cracking", {{"oil", 1500.0, 1.0}}, {{"naphtha", 1200.0, 1.0}, {"naphtha", 800.0, 1.0}});
    // 3: probabilistic byproduct (2000 * 0.1 = 200)
    addRecipe("r_chance", "Byproduct Oil", {{"oil", 500.0, 1.0}}, {{"naphtha", 2000.0, 0.1}});
    // 4: equal yield tie with r_small (500)
    addRecipe("r_small_alt", "Alt Naphtha", {{"oil", 1000.0, 1.0}}, {{"naphtha", 500.0, 1.0}});
    // 5: consumer small (250)
    addRecipe("r_use_small", "Burn Small", {{"naphtha", 250.0, 1.0}}, {{"gas", 100.0, 1.0}});
    // 6: consumer large (3000)
    addRecipe("r_use_large", "Crack Large", {{"naphtha", 3000.0, 1.0}}, {{"gas", 1200.0, 1.0}});

    // Direct helper checks
    EXPECT_DOUBLE_EQ(
        gamedata::computeContextResourceQuantity(pkg.recipes[2], gamedata::RecipeSearchContextKind::ProducingResource, "naphtha"),
        2000.0);
    EXPECT_DOUBLE_EQ(
        gamedata::computeContextResourceQuantity(pkg.recipes[3], gamedata::RecipeSearchContextKind::ProducingResource, "naphtha"),
        200.0);
    EXPECT_DOUBLE_EQ(
        gamedata::computeContextResourceQuantity(pkg.recipes[6], gamedata::RecipeSearchContextKind::ConsumingResource, "naphtha"),
        3000.0);
    EXPECT_DOUBLE_EQ(
        gamedata::computeContextResourceQuantity(pkg.recipes[1], gamedata::RecipeSearchContextKind::All, "naphtha"),
        0.0);

    const gamedata::RecipeSearchIndex index = gamedata::RecipeSearchIndex::build(pkg);
    gamedata::RecipeSearchState state;

    // 1. ProducingResource + Quantity descending -> highest Naphtha yield first (4000, 2000, 500, 500, 200)
    gamedata::RecipePickerRequest req;
    req.context_kind = gamedata::RecipeSearchContextKind::ProducingResource;
    req.context_resource_id = "naphtha";
    req.sort_kind = gamedata::RecipePickerSortKind::Quantity;
    req.sort_descending = true;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1, 2, 0, 4, 3}));

    // 2. Quantity ascending -> reverses order (200, 500, 500, 2000, 4000) with stable index tie-break
    req.sort_descending = false;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{3, 0, 4, 2, 1}));

    // 3. Quantity descending with a text filter still prioritizes highest yield first
    req.sort_descending = true;
    req.raw_query = "oil";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1, 2, 0, 4, 3}));

    // 4. Relevance with pin-context and empty query also ranks highest yield first
    req.raw_query = "";
    req.sort_kind = gamedata::RecipePickerSortKind::Relevance;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1, 2, 0, 4, 3}));

    // 5. Relevance with pin-context and non-empty query ranks text relevance tier first,
    //    breaking ties within the same tier by higher context quantity, then shorter name.
    //    Query "oil" matches name of r_distill (1, qty 4000) and r_chance (3, qty 200) in tier 3,
    //    while r_split (2, qty 2000), r_small_alt (4, qty 500, "Alt Naphtha"), and r_small (0, qty 500, "Small Naphtha")
    //    match input "Crude Oil" (tier 5).
    req.raw_query = "oil";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{1, 3, 2, 4, 0}));

    // 6. Explicit Name sort still overrides quantity order
    req.raw_query = "";
    req.sort_kind = gamedata::RecipePickerSortKind::Name;
    req.sort_descending = false;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{4, 3, 1, 0, 2}));

    // 7. ConsumingResource + Quantity descending -> highest Naphtha consumer first (3000, 250)
    req.context_kind = gamedata::RecipeSearchContextKind::ConsumingResource;
    req.sort_kind = gamedata::RecipePickerSortKind::Quantity;
    req.sort_descending = true;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{6, 5}));

    // 8. Context dismissed (All) with Quantity requested -> falls back gracefully to Relevance (pack order)
    req.context_kind = gamedata::RecipeSearchContextKind::All;
    req.context_resource_id = "";
    req.sort_kind = gamedata::RecipePickerSortKind::Quantity;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0, 1, 2, 3, 4, 5, 6}));
}

TEST(IconSourceResolverTest, ResolveUiIconFromLoosePngAndPak) {
    TempDirGuard tmp("ui_icon_resolve");
    const std::filesystem::path pkgRoot = tmp.path();
    const std::filesystem::path iconRoot = pkgRoot / "icons";

    const auto loosePng = makeTaggedPng1x1(200, 100, 255);
    const auto pakPng = makeTaggedPng1x1(50, 220, 180);
    std::filesystem::create_directories(iconRoot / "ui");
    {
        std::ofstream ofs(iconRoot / "ui" / "somersloop.png", std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(loosePng.data()),
                  static_cast<std::streamsize>(loosePng.size()));
    }

    IconSourceResolver resolver;
    IconPackageDescriptor desc;
    desc.package_id = "ui-test-pkg";
    desc.game_id = "satisfactory";
    desc.package_root = pkgRoot;
    desc.icon_root = iconRoot;
    resolver.registerPackage(desc);

    WorkerPakStreams streams;
    EXPECT_EQ(makeIconKey(IconKind::Ui, "somersloop"), "ui/somersloop");

    // 1. Loose icons/ui/somersloop.png
    {
        auto res = resolver.resolve(IconRef{"ui-test-pkg", IconKind::Ui, "somersloop", ""}, streams);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->bytes, loosePng);
    }

    // 2. icons.pak overrides loose ui/somersloop.png after re-registration
    {
        std::vector<gamedata::IconPakInput> entries = {
            gamedata::IconPakInput{"ui/somersloop", "", {}, pakPng, 1, 1}
        };
        std::string err;
        ASSERT_TRUE(gamedata::IconPakWriter::write(pkgRoot / "icons.pak", entries, &err)) << err;
        bool changed = false;
        resolver.registerPackage(desc, &changed);
        EXPECT_TRUE(changed);

        auto res = resolver.resolve(IconRef{"ui-test-pkg", IconKind::Ui, "somersloop", ""}, streams);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->bytes, pakPng);
    }
}

TEST(RecipeSearchIndexTest, ExtraPortsProducerConsumerSearchQuantityAndGlobalsToggle) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "ep_test", "name": "ExtraPorts Test", "data_version": "1.0" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "attributes": {
        "machine": {
          "power": { "type": "number", "default": 0 }
        }
      },
      "option_sets": {
        "power_modes": {
          "options": [
            { "key": "metric", "label": "Metric" },
            { "key": "resource", "label": "Resource" },
            { "key": "both", "label": "Both" }
          ]
        }
      },
      "globals": {
        "power_mode": { "type": "enum", "option_set": "power_modes", "default": "metric" }
      },
      "resources": [
        { "id": "power", "name": "Power", "kind": "item" },
        { "id": "coal", "name": "Coal", "kind": "item" },
        { "id": "iron-ore", "name": "Iron Ore", "kind": "item" },
        { "id": "iron-ingot", "name": "Iron Ingot", "kind": "item" }
      ],
      "profiles": {
        "base": {
          "let": {
            "use_power_ports": "global.power_mode != 'metric'",
            "net_power": "machine.power",
            "native_power_out": "false"
          },
          "craft_time": "recipe.time",
          "extra_ports": [
            {
              "id": "power_in",
              "dir": "in",
              "resource": "power",
              "amount": "net_power * craft_time",
              "enabled": "use_power_ports && net_power > 0"
            },
            {
              "id": "power_out",
              "dir": "out",
              "resource": "power",
              "amount": "-net_power * craft_time",
              "enabled": "use_power_ports && !native_power_out && net_power < 0"
            }
          ]
        },
        "geo": {
          "extends": "base",
          "let": { "native_power_out": "true" }
        }
      },
      "machines": [
        { "id": "geothermal", "name": "Geothermal Generator", "profile": "geo", "attrs": { "power": -100 } },
        { "id": "coal-gen", "name": "Coal Generator", "profile": "base", "attrs": { "power": -75 } },
        { "id": "smelter", "name": "Smelter", "profile": "base", "attrs": { "power": 4 } }
      ],
      "recipes": [
        { "id": "r-geo", "name": "Geothermal Power", "machines": ["geothermal"], "time": 1.0, "in": [], "out": [["power", 10]] },
        { "id": "r-coal-power", "name": "Coal Power", "machines": ["coal-gen"], "time": 4.0, "in": [["coal", 1]], "out": [] },
        { "id": "r-smelt", "name": "Iron Ingot", "machines": ["smelter"], "time": 2.0, "in": [["iron-ore", 1]], "out": [["iron-ingot", 1]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    const auto index = gamedata::RecipeSearchIndex::build(pkg);
    EXPECT_TRUE(index.hasAnyExtraPorts());
    EXPECT_TRUE(index.couldExtraPortsMatchResource("power"));
    EXPECT_FALSE(index.couldExtraPortsMatchResource("iron-ore"));

    gamedata::RecipeSearchState state;

    // 1. Unrelated resource lookup must NOT trigger extra_ports evaluation at all.
    const auto globalsMetric = gamedata::resolveProjectGlobals(pkg, {});
    {
        gamedata::RecipePickerRequest req;
        req.context_kind = gamedata::RecipeSearchContextKind::ProducingResource;
        req.context_resource_id = "iron-ingot";
        req.globals = &globalsMetric;
        req.globals_revision = 1;
        EXPECT_TRUE(state.update(pkg, index, req));
        EXPECT_EQ(state.results(), (std::vector<uint32_t>{2}));
        EXPECT_EQ(state.stats().extra_ports_eval_runs, 0u);
    }

    // 2. In metric mode, only Geothermal statically produces power; no power consumers.
    {
        gamedata::RecipePickerRequest req;
        req.context_kind = gamedata::RecipeSearchContextKind::ProducingResource;
        req.context_resource_id = "power";
        req.globals = &globalsMetric;
        req.globals_revision = 1;
        EXPECT_TRUE(state.update(pkg, index, req));
        EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
        EXPECT_EQ(state.stats().extra_ports_eval_runs, 1u);

        req.context_kind = gamedata::RecipeSearchContextKind::ConsumingResource;
        EXPECT_TRUE(state.update(pkg, index, req));
        EXPECT_TRUE(state.results().empty());
        EXPECT_EQ(state.stats().extra_ports_eval_runs, 1u); // Cached for globals_revision == 1

        req.context_kind = gamedata::RecipeSearchContextKind::All;
        req.context_resource_id = "";
        req.raw_query = "out:power";
        EXPECT_TRUE(state.update(pkg, index, req));
        EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
        EXPECT_EQ(state.stats().extra_ports_eval_runs, 1u);

        EXPECT_TRUE(state.evaluateVisibleExtraPorts(pkg, index, 1, "coal-gen", &globalsMetric, 1).empty());
    }

    // 3. Switch global.power_mode -> "resource" (globals_revision = 2):
    //    Coal Generator now emits xout:power_out = 75 * 4 = 300 MJ, Smelter consumes xin:power_in = 8 MJ.
    const auto globalsResource = gamedata::resolveProjectGlobals(
        pkg, {{"power_mode", gamedata::ParamValue::string("resource")}});
    ASSERT_EQ(globalsResource.status_by_global.at("power_mode"), gamedata::EvalStatus::OK);
    {
        gamedata::RecipePickerRequest req;
        req.context_kind = gamedata::RecipeSearchContextKind::ProducingResource;
        req.context_resource_id = "power";
        req.globals = &globalsResource;
        req.globals_revision = 2;
        EXPECT_TRUE(state.update(pkg, index, req));
        // Coal Power (300 MJ) sorts ahead of Geothermal Power (10 MJ) by context quantity!
        EXPECT_EQ(state.results(), (std::vector<uint32_t>{1, 0}));
        EXPECT_EQ(state.stats().extra_ports_eval_runs, 2u);

        req.context_kind = gamedata::RecipeSearchContextKind::ConsumingResource;
        EXPECT_TRUE(state.update(pkg, index, req));
        EXPECT_EQ(state.results(), (std::vector<uint32_t>{2}));
        EXPECT_EQ(state.stats().extra_ports_eval_runs, 2u); // Cached

        // Searching by output resource (`out:power` and Output quick scope) surfaces both!
        // Same relevance tier -> shorter name ("Coal Power") sorts before "Geothermal Power".
        req.context_kind = gamedata::RecipeSearchContextKind::All;
        req.context_resource_id = "";
        req.raw_query = "out:power";
        EXPECT_TRUE(state.update(pkg, index, req));
        EXPECT_EQ(state.results(), (std::vector<uint32_t>{1, 0}));

        req.raw_query = "power";
        req.quick_scope = gamedata::RecipeSearchScope::Output;
        EXPECT_TRUE(state.update(pkg, index, req));
        EXPECT_EQ(state.results(), (std::vector<uint32_t>{1, 0}));

        req.raw_query = "in:power";
        req.quick_scope = gamedata::RecipeSearchScope::Any;
        EXPECT_TRUE(state.update(pkg, index, req));
        EXPECT_EQ(state.results(), (std::vector<uint32_t>{2}));

        // Narrowing from "out:power" -> "out:power coal" keeps Coal Power.
        req.raw_query = "out:power";
        EXPECT_TRUE(state.update(pkg, index, req));
        req.raw_query = "out:power coal";
        EXPECT_TRUE(state.update(pkg, index, req));
        EXPECT_EQ(state.results(), (std::vector<uint32_t>{1}));

        // Visible row extra ports expose Coal Generator's active xout:power_out (300 MJ).
        const auto& coalExtra = state.evaluateVisibleExtraPorts(
            pkg, index, 1, "coal-gen", &globalsResource, 2);
        ASSERT_EQ(coalExtra.size(), 1u);
        EXPECT_EQ(coalExtra[0].dir, "out");
        EXPECT_EQ(coalExtra[0].resource, "power");
        EXPECT_DOUBLE_EQ(coalExtra[0].amount_per_craft, 300.0);
    }
}

TEST(RecipeSearchIndexTest, DynamicExtraPortsResourceParamAndMultiMachineSelection) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "dyn_ep", "name": "Dynamic ExtraPorts", "data_version": "1.0" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "resources": [
        { "id": "iron-ore", "name": "Iron Ore", "kind": "item" },
        { "id": "iron-plate", "name": "Iron Plate", "kind": "item" },
        { "id": "coal", "name": "Coal", "kind": "item", "tags": ["fuel"] },
        { "id": "power", "name": "Power", "kind": "item" }
      ],
      "parameters": {
        "fuel": {
          "type": "resource_choice",
          "default": "coal",
          "tag": "fuel"
        }
      },
      "profiles": {
        "burner": {
          "params": ["fuel"],
          "craft_time": "recipe.time",
          "extra_ports": [
            { "id": "fuel_in", "dir": "in", "resource_param": "fuel", "amount": "0.5" }
          ]
        },
        "electric": {
          "craft_time": "recipe.time",
          "extra_ports": [
            { "id": "power_in", "dir": "in", "resource": "power", "amount": "18" }
          ]
        }
      },
      "machines": [
        { "id": "burner-furnace", "name": "Stone Furnace", "profile": "burner" },
        { "id": "electric-furnace", "name": "Electric Furnace", "profile": "electric" }
      ],
      "recipes": [
        {
          "id": "r-plate",
          "name": "Iron Plate",
          "machines": ["burner-furnace", "electric-furnace"],
          "time": 3.2,
          "in": [["iron-ore", 1]],
          "out": [["iron-plate", 1]]
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    const auto index = gamedata::RecipeSearchIndex::build(pkg);
    const auto globals = gamedata::resolveProjectGlobals(pkg, {});
    gamedata::RecipeSearchState state;

    // Multi-machine recipe appears as a consumer of both coal (via burner) and power (via electric).
    gamedata::RecipePickerRequest req;
    req.context_kind = gamedata::RecipeSearchContextKind::ConsumingResource;
    req.context_resource_id = "coal";
    req.globals = &globals;
    req.globals_revision = 1;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
    EXPECT_EQ(
        state.findCompatibleMachineForContext(
            pkg, index, 0, gamedata::RecipeSearchContextKind::ConsumingResource, "coal", &globals, 1),
        "burner-furnace");

    req.context_resource_id = "power";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
    EXPECT_EQ(
        state.findCompatibleMachineForContext(
            pkg, index, 0, gamedata::RecipeSearchContextKind::ConsumingResource, "power", &globals, 1),
        "electric-furnace");
}

TEST(RecipeSearchIndexTest, ExtraPortsBatchEquivalenceSpecializationOverridesAndTargetedCaching) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "ep_batch_eq", "name": "ExtraPorts Batch Equivalence", "data_version": "1.0" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "attributes": {
        "machine": {
          "min_tier": { "type": "number", "default": 1 },
          "max_tier": { "type": "number", "default": 4 },
          "uses_pyro": { "type": "bool", "default": false }
        },
        "recipe": {
          "eut": { "type": "number", "default": 32 }
        },
        "port": {
          "oredict_tag": { "type": "string", "default": "" }
        }
      },
      "option_sets": {
        "power_modes": {
          "options": [
            { "key": "metric", "label": "Metric" },
            { "key": "resource", "label": "Resource" }
          ]
        },
        "tiers": {
          "attrs": {
            "t": { "type": "number", "default": 1 },
            "v": { "type": "number", "default": 32 }
          },
          "options": [
            { "key": "ulv", "label": "ULV", "attrs": { "t": 0, "v": 8 } },
            { "key": "lv",  "label": "LV",  "attrs": { "t": 1, "v": 32 } },
            { "key": "mv",  "label": "MV",  "attrs": { "t": 2, "v": 128 } },
            { "key": "hv",  "label": "HV",  "attrs": { "t": 3, "v": 512 } }
          ]
        }
      },
      "globals": {
        "power_mode": { "type": "enum", "option_set": "power_modes", "default": "metric" }
      },
      "parameters": {
        "voltage_tier": {
          "type": "enum",
          "option_set": "tiers",
          "allowed_if": "option.t >= machine.min_tier && option.t <= machine.max_tier && option.v >= recipe.eut"
        },
        "input_slot_1": {
          "type": "resource_choice",
          "tag": "oredict_choice",
          "allowed_if": "port.oredict_tag == '' || has_tag(option, port.oredict_tag)"
        }
      },
      "resources": [
        { "id": "eu", "name": "EU", "kind": "item" },
        { "id": "fluid-steam", "name": "Steam", "kind": "item" },
        { "id": "fluid-pyro", "name": "Pyrotheum", "kind": "item" },
        { "id": "iron-ore", "name": "Iron Ore", "kind": "item", "tags": ["oredict_choice", "ore_iron"] },
        { "id": "iron-dust", "name": "Iron Dust", "kind": "item", "tags": ["oredict_choice", "dust_iron"] },
        { "id": "iron-ingot", "name": "Iron Ingot", "kind": "item" }
      ],
      "profiles": {
        "electric": {
          "params": ["input_slot_1", "voltage_tier"],
          "let": {
            "eu_in": "if(recipe.eut > 0, param.voltage_tier.v, 0)",
            "pyro_rate": "if(machine.uses_pyro, 10, 0)"
          },
          "requires": [
            { "expr": "param.voltage_tier.v >= recipe.eut", "message": "tier too low" }
          ],
          "craft_time": "recipe.time",
          "extra_ports": [
            {
              "id": "eu_in",
              "dir": "in",
              "resource": "eu",
              "amount": "eu_in * craft_time",
              "enabled": "global.power_mode != 'metric' && eu_in > 0"
            },
            {
              "id": "pyro",
              "dir": "in",
              "resource": "fluid-pyro",
              "amount": "pyro_rate * craft_time",
              "enabled": "pyro_rate > 0"
            }
          ]
        },
        "steam": {
          "params": ["input_slot_1"],
          "let": { "steam_rate": "recipe.eut * 2" },
          "requires": [
            { "expr": "recipe.eut <= 32", "message": "too high tier for steam" }
          ],
          "craft_time": "recipe.time * 2",
          "extra_ports": [
            {
              "id": "steam",
              "dir": "in",
              "resource": "fluid-steam",
              "amount": "steam_rate * craft_time",
              "enabled": "steam_rate > 0"
            }
          ]
        }
      },
      "machines": [
        { "id": "lv-smelter", "name": "LV Smelter", "profile": "electric", "attrs": { "min_tier": 1, "max_tier": 2, "uses_pyro": false } },
        { "id": "volcanus", "name": "Volcanus", "profile": "electric", "attrs": { "min_tier": 2, "max_tier": 3, "uses_pyro": true } },
        { "id": "steam-smelter", "name": "Steam Smelter", "profile": "steam" }
      ],
      "recipes": [
        {
          "id": "r-lv-oredict",
          "name": "Smelt OreDict Iron",
          "machines": ["lv-smelter", "volcanus", "steam-smelter"],
          "time": 2.0,
          "attrs": { "eut": 32 },
          "in": [{ "resource_param": "input_slot_1", "amount": 1, "attrs": { "oredict_tag": "ore_iron" } }],
          "out": [["iron-ingot", 1]]
        },
        {
          "id": "r-hv-only",
          "name": "HV Smelt",
          "machines": ["lv-smelter", "volcanus", "steam-smelter"],
          "time": 3.0,
          "attrs": { "eut": 512 },
          "in": [["iron-dust", 1]],
          "out": [["iron-ingot", 1]]
        },
        {
          "id": "r-override-pyro",
          "name": "Override Pyro On LV",
          "machines": ["lv-smelter"],
          "time": 4.0,
          "attrs": { "eut": 32 },
          "in": [["iron-ore", 1]],
          "out": [["iron-ingot", 1]],
          "overrides": {
            "let": { "pyro_rate": "25" }
          }
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    const auto index = gamedata::RecipeSearchIndex::build(pkg);
    const std::unordered_map<std::string, gamedata::ParamValue> emptyParams;

    // Verify 100% equivalence between evaluateMachineExtraPortsBatch, evaluateNodeExtraPorts,
    // and full evaluateNode in both metric and resource modes (including overrides & BLOCKED recipes).
    for (const std::string& mode : {std::string("metric"), std::string("resource")}) {
        const auto globals = gamedata::resolveProjectGlobals(
            pkg, {{"power_mode", gamedata::ParamValue::string(mode)}});

        for (size_t mi = 0; mi < pkg.machines.size(); ++mi) {
            const auto& mach = pkg.machines[mi];
            const auto& mRecipes = index.byMachine(mi);
            std::unordered_map<uint32_t, std::vector<gamedata::EvaluatedExtraPortEntry>> batchByRecipe;
            gamedata::evaluateMachineExtraPortsBatch(
                pkg, mach, mRecipes, globals, nullptr,
                [&](uint32_t rIdx, const std::vector<gamedata::EvaluatedExtraPortEntry>& entries) {
                    batchByRecipe[rIdx] = entries;
                });

            for (uint32_t rIdx : mRecipes) {
                const auto& r = pkg.recipes[rIdx];
                const auto full = gamedata::evaluateNode(pkg, mach.id, r.id, emptyParams, globals);
                const auto single = gamedata::evaluateNodeExtraPorts(pkg, mach.id, r.id, globals);
                const size_t extraStart = r.in.size() + r.out.size();
                std::vector<gamedata::EvaluatedPort> fullExtra;
                for (size_t pi = extraStart; pi < full.ports.size(); ++pi) {
                    if (full.ports[pi].active && !full.ports[pi].resource.empty()) {
                        fullExtra.push_back(full.ports[pi]);
                    }
                }
                ASSERT_EQ(single.size(), fullExtra.size()) << "mode=" << mode << " m=" << mach.id << " r=" << r.id;
                const auto batchIt = batchByRecipe.find(rIdx);
                if (fullExtra.empty()) {
                    EXPECT_EQ(batchIt, batchByRecipe.end()) << "mode=" << mode << " m=" << mach.id << " r=" << r.id;
                } else {
                    ASSERT_NE(batchIt, batchByRecipe.end()) << "mode=" << mode << " m=" << mach.id << " r=" << r.id;
                    ASSERT_EQ(batchIt->second.size(), fullExtra.size());
                    for (size_t k = 0; k < fullExtra.size(); ++k) {
                        EXPECT_EQ(batchIt->second[k].resource_id, fullExtra[k].resource);
                        EXPECT_EQ(batchIt->second[k].is_input, (fullExtra[k].dir != "out"));
                        EXPECT_NEAR(batchIt->second[k].amount_per_craft, fullExtra[k].amount_per_craft, 1e-9);
                    }
                }
            }
        }
    }

    // Verify targeted per-machine lazy caching in RecipeSearchState:
    // Querying "fluid-steam" evaluates only steam-smelter, then "fluid-pyro" incrementally
    // evaluates electric machines (and picks up r-override-pyro via overrides.let!).
    const auto globalsMetric = gamedata::resolveProjectGlobals(pkg, {});
    gamedata::RecipeSearchState state;

    gamedata::RecipePickerRequest req;
    req.context_kind = gamedata::RecipeSearchContextKind::ConsumingResource;
    req.context_resource_id = "fluid-steam";
    req.globals = &globalsMetric;
    req.globals_revision = 1;
    EXPECT_TRUE(state.update(pkg, index, req));
    // r-hv-only (512 EU/t) is blocked by steam requires (<= 32), so only r-lv-oredict (idx 0) matches.
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
    EXPECT_EQ(state.stats().extra_ports_eval_runs, 1u);

    req.context_resource_id = "fluid-pyro";
    EXPECT_TRUE(state.update(pkg, index, req));
    // r-lv-oredict (volcanus: 20), r-hv-only (volcanus: 30), r-override-pyro (lv-smelter override: 100).
    // Context quantity sorting orders descending: idx 2 (100), idx 1 (30), idx 0 (20).
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{2, 1, 0}));
    EXPECT_EQ(state.stats().extra_ports_eval_runs, 2u);

    // Re-querying fluid-steam and fluid-pyro must now hit the cache (no further eval runs).
    req.context_resource_id = "fluid-steam";
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results(), (std::vector<uint32_t>{0}));
    EXPECT_EQ(state.stats().extra_ports_eval_runs, 2u);
}

TEST(RecipeSearchIndexTest, LargeResourceChoiceAndParallelExtraPortsBatchPerformance) {
    // Stress-test the two compounding bottlenecks from GTNH 2.9.2:
    // 1. A resource_choice parameter with 1,000 tagged candidates (formerly O(K^2) std::find).
    // 2. > 4,096 recipes on machines with extra_ports + recipe-dependent Enum param (parallel path).
    nlohmann::json j = {
        {"schema_version", 4},
        {"game", {{"id", "perf_ep"}, {"name", "Perf ExtraPorts"}, {"data_version", "1.0"}}},
        {"units", {{"recipe_time", "s"}, {"default_rate", "min"}}},
        {"attributes", {
            {"machine", {{"min_tier", {{"type", "number"}, {"default", 1}}},
                         {"max_tier", {{"type", "number"}, {"default", 3}}}}},
            {"recipe", {{"eut", {{"type", "number"}, {"default", 32}}}}},
            {"port", {{"oredict_tag", {{"type", "string"}, {"default", ""}}}}}
        }},
        {"option_sets", {
            {"tiers", {
                {"attrs", {{"t", {{"type", "number"}, {"default", 1}}},
                           {"v", {{"type", "number"}, {"default", 32}}}}},
                {"options", {
                    {{"key", "ulv"}, {"label", "ULV"}, {"attrs", {{"t", 0}, {"v", 8}}}},
                    {{"key", "lv"},  {"label", "LV"},  {"attrs", {{"t", 1}, {"v", 32}}}},
                    {{"key", "mv"},  {"label", "MV"},  {"attrs", {{"t", 2}, {"v", 128}}}},
                    {{"key", "hv"},  {"label", "HV"},  {"attrs", {{"t", 3}, {"v", 512}}}}
                }}
            }}
        }},
        {"parameters", {
            {"input_slot_1", {
                {"type", "resource_choice"},
                {"tag", "oredict_choice"},
                {"allowed_if", "port.oredict_tag == '' || has_tag(option, port.oredict_tag)"}
            }},
            {"voltage_tier", {
                {"type", "enum"},
                {"option_set", "tiers"},
                {"allowed_if", "option.t >= machine.min_tier && option.t <= machine.max_tier && option.v >= recipe.eut"}
            }}
        }},
        {"profiles", {
            {"elec", {
                {"params", {"input_slot_1", "voltage_tier"}},
                {"let", {{"eu_in", "param.voltage_tier.v"}}},
                {"craft_time", "recipe.time"},
                {"extra_ports", {
                    {{"id", "eu_in"}, {"dir", "in"}, {"resource", "eu"},
                     {"amount", "eu_in * craft_time"}, {"enabled", "eu_in > 0"}}
                }}
            }}
        }},
        {"machines", {
            {{"id", "elec-m"}, {"name", "Electric Machine"}, {"profile", "elec"},
             {"attrs", {{"min_tier", 1}, {"max_tier", 3}}}}
        }}
    };

    nlohmann::json resources = nlohmann::json::array();
    resources.push_back({{"id", "eu"}, {"name", "EU"}, {"kind", "item"}});
    resources.push_back({{"id", "out-item"}, {"name", "Output"}, {"kind", "item"}});
    for (int i = 0; i < 1000; ++i) {
        nlohmann::json tags = nlohmann::json::array({"oredict_choice"});
        if (i == 998 || i == 999) {
            tags.push_back("rare_ore");
        }
        resources.push_back({
            {"id", "cand-" + std::to_string(i)},
            {"name", "Candidate " + std::to_string(i)},
            {"kind", "item"},
            {"tags", tags}
        });
    }
    j["resources"] = std::move(resources);

    constexpr int kNumRecipes = 6000; // Exceeds kParallelThreshold (4096)
    nlohmann::json recipes = nlohmann::json::array();
    for (int i = 0; i < kNumRecipes; ++i) {
        const double eut = (i % 3 == 0) ? 32.0 : ((i % 3 == 1) ? 128.0 : 512.0);
        recipes.push_back({
            {"id", "r-" + std::to_string(i)},
            {"name", "Recipe " + std::to_string(i)},
            {"machines", nlohmann::json::array({"elec-m"})},
            {"time", 1.0},
            {"attrs", {{"eut", eut}}},
            {"in", nlohmann::json::array({nlohmann::json{
                {"resource_param", "input_slot_1"},
                {"amount", 1},
                {"attrs", {{"oredict_tag", "rare_ore"}}}
            }})},
            {"out", nlohmann::json::array({nlohmann::json::array({"out-item", 1})})}
        });
    }
    j["recipes"] = std::move(recipes);

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(j.dump(), {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    // 1. Verify O(1) candidate_resource_set and fast O(K) full evaluateNode on 1,000 candidates.
    const gamedata::ParameterDef* slotParam = pkg.findParameter("input_slot_1");
    ASSERT_NE(slotParam, nullptr);
    EXPECT_EQ(slotParam->candidate_resources.size(), 1000u);
    EXPECT_EQ(slotParam->candidate_resource_set.size(), 1000u);
    EXPECT_TRUE(slotParam->hasCandidateResource("cand-999"));
    EXPECT_FALSE(slotParam->hasCandidateResource("nonexistent"));

    const auto globals = gamedata::resolveProjectGlobals(pkg, {});
    const auto fullEval = gamedata::evaluateNode(pkg, "elec-m", "r-0", {}, globals);
    EXPECT_EQ(fullEval.status, gamedata::EvalStatus::OK);
    ASSERT_TRUE(fullEval.resolved_params.contains("input_slot_1"));
    EXPECT_EQ(fullEval.resolved_params.at("input_slot_1").asString(), "cand-998");
    ASSERT_TRUE(fullEval.param_ui.contains("input_slot_1"));
    EXPECT_EQ(fullEval.param_ui.at("input_slot_1").allowed_resources,
              (std::vector<std::string>{"cand-998", "cand-999"}));

    // 2. Verify parallel extra_ports indexing across all 6,000 OreDict recipes is accurate & fast.
    const auto index = gamedata::RecipeSearchIndex::build(pkg);
    gamedata::RecipeSearchState state;
    gamedata::RecipePickerRequest req;
    req.raw_query = "in:eu";
    req.globals = &globals;
    req.globals_revision = 1;
    EXPECT_TRUE(state.update(pkg, index, req));
    EXPECT_EQ(state.results().size(), static_cast<size_t>(kNumRecipes));

    // Verify context quantity sorting reflects the resolved voltage_tier (512 > 128 > 32).
    req.raw_query = "";
    req.context_kind = gamedata::RecipeSearchContextKind::ConsumingResource;
    req.context_resource_id = "eu";
    EXPECT_TRUE(state.update(pkg, index, req));
    ASSERT_EQ(state.results().size(), static_cast<size_t>(kNumRecipes));
    // Recipes with i % 3 == 2 have eut=512 (first), i % 3 == 1 have 128 (middle), i % 3 == 0 have 32 (last).
    EXPECT_EQ(state.results().front() % 3u, 2u);
    EXPECT_EQ(state.results().back() % 3u, 0u);
    EXPECT_EQ(state.stats().extra_ports_eval_runs, 1u);
}

} // namespace
