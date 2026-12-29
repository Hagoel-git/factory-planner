#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <vector>

#include "core/data/GameDataLoader.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/ProductionGenerator.h"
#include "services/ProjectIo.h"
#include "tools/generate_tool/GenerateCli.h"

namespace {

struct TempDirGuard {
    std::filesystem::path dir;

    explicit TempDirGuard(const std::string& prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = std::filesystem::temp_directory_path() /
              ("fp_gen_cli_test_" + prefix + "_" + std::to_string(stamp));
        std::filesystem::create_directories(dir);
    }

    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

std::filesystem::path satisfactoryFixturePath() {
    return std::filesystem::path(FP_TEST_DATA_DIR) / "satisfactory" / "game.json";
}

} // namespace

TEST(GenerateToolTest, HelpAndVersionReturnZero) {
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({"--help"}, out, err);
        EXPECT_EQ(rc, 0);
        EXPECT_NE(out.str().find("--pack"), std::string::npos);
        EXPECT_NE(out.str().find("--trace-cone"), std::string::npos);
        EXPECT_TRUE(err.str().empty());
    }
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({"--version"}, out, err);
        EXPECT_EQ(rc, 0);
        EXPECT_NE(out.str().find("generate_tool"), std::string::npos);
        EXPECT_TRUE(err.str().empty());
    }
}

TEST(GenerateToolTest, MissingRequiredArgsReturnsTwo) {
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({"--target", "iron_plate=60/min"}, out, err);
        EXPECT_EQ(rc, 2);
        EXPECT_NE(err.str().find("--pack"), std::string::npos);
    }
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({"--pack", satisfactoryFixturePath().string()}, out, err);
        EXPECT_EQ(rc, 2);
        EXPECT_NE(err.str().find("--target"), std::string::npos);
    }
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({"--unknown-flag"}, out, err);
        EXPECT_EQ(rc, 2);
        EXPECT_NE(err.str().find("unknown option"), std::string::npos);
    }
}

TEST(GenerateToolTest, SatisfactoryJsonTraceAndSaveRoundTrip) {
    TempDirGuard tmp("save_rt");
    const std::filesystem::path outFpp = tmp.dir / "iron_plate.fpp";

    std::ostringstream out, err;
    const int rc = generate_tool::runGenerateCli({
        "--pack", satisfactoryFixturePath().string(),
        "--target", "iron-plate=60/min",
        "--objective", "machines",
        "--trace-cone",
        "--json",
        "--save", outFpp.string()
    }, out, err);

    ASSERT_EQ(rc, 0) << "stderr:\n" << err.str();

    const auto j = nlohmann::json::parse(out.str());
    EXPECT_EQ(j.at("status").get<std::string>(), "SUCCESS");
    EXPECT_TRUE(j.at("wysiwyg_verified").get<bool>());
    EXPECT_GT(j.at("total_machines").get<double>(), 0.0);
    EXPECT_GE(j.at("total_built_machines").get<double>(), j.at("total_machines").get<double>() - 1e-6);
    EXPECT_FALSE(j.at("active_recipes").empty());
    EXPECT_TRUE(j.contains("cone_trace"));
    EXPECT_FALSE(j.at("cone_trace").at("large_cone_mode").get<bool>());
    EXPECT_GT(j.at("cone_trace").at("lp_row_count").get<size_t>(), 0u);
    EXPECT_GT(j.at("cone_trace").at("lp_col_count").get<size_t>(), 0u);
    EXPECT_EQ(j.at("saved_path").get<std::string>(), outFpp.string());

    // Verify the saved .fpp file is valid ProjectIO v2 format and deserializes cleanly.
    ASSERT_TRUE(std::filesystem::exists(outFpp));
    ProjectLoadHeader header;
    std::string hdrErr;
    ASSERT_TRUE(ProjectIO::readAndValidateProjectHeader(outFpp, header, hdrErr)) << hdrErr;
    EXPECT_EQ(header.game_id, "satisfactory");

    auto pkg = std::make_shared<gamedata::GamePackage>();
    gamedata::LoadReport loadRep;
    ASSERT_TRUE(gamedata::loadGamePackage(satisfactoryFixturePath(), *pkg, loadRep));
    FactoryGraph loadedGraph(pkg);
    ASSERT_TRUE(loadedGraph.deserialize(header.project_json.at("graph_data"), pkg))
        << loadedGraph.getLastLoadError();
    EXPECT_GT(loadedGraph.getNodes().size(), 0u);
}

TEST(GenerateToolTest, StrictInfeasibleReturnsOneAndHumanOutput) {
    std::ostringstream out, err;
    const int rc = generate_tool::runGenerateCli({
        "--pack", satisfactoryFixturePath().string(),
        "--target", "iron-plate=60/min",
        "--strict",
        "--trace-cone"
    }, out, err);

    EXPECT_EQ(rc, 1);
    EXPECT_NE(out.str().find("Status: INFEASIBLE"), std::string::npos);
    EXPECT_NE(out.str().find("Infeasible (Tier"), std::string::npos);
    EXPECT_NE(out.str().find("Cone Trace:"), std::string::npos);
}

TEST(GenerateToolTest, StrictWithRequiredInputAndMetricObjectiveSucceeds) {
    std::ostringstream out, err;
    const int rc = generate_tool::runGenerateCli({
        "--pack", satisfactoryFixturePath().string(),
        "--target=iron-plate=60/min",
        "--input=iron-ore",
        "--strict",
        "--objective=metric:power",
        "--byproduct=forbid",
        "--json"
    }, out, err);

    ASSERT_EQ(rc, 0) << "stderr:\n" << err.str();
    const auto j = nlohmann::json::parse(out.str());
    EXPECT_EQ(j.at("status").get<std::string>(), "SUCCESS");
    EXPECT_EQ(j.at("mode").get<std::string>(), "strict");
    EXPECT_EQ(j.at("objective").get<std::string>(), "metric:power");
    EXPECT_EQ(j.at("byproduct_policy").get<std::string>(), "forbid");
    EXPECT_FALSE(j.at("used_inputs").empty());
    EXPECT_EQ(j.at("used_inputs")[0].at("resource_id").get<std::string>(), "iron-ore");
}

TEST(GenerateToolTest, BlacklistInputTriggersInfeasible) {
    std::ostringstream out, err;
    const int rc = generate_tool::runGenerateCli({
        "--pack", satisfactoryFixturePath().string(),
        "--target", "iron-plate=60/min",
        "--blacklist-input", "iron-ore",
        "--json"
    }, out, err);

    EXPECT_EQ(rc, 1);
    const auto j = nlohmann::json::parse(out.str());
    EXPECT_EQ(j.at("status").get<std::string>(), "INFEASIBLE");
    EXPECT_TRUE(j.contains("infeasibility"));
    EXPECT_GE(j.at("infeasibility").at("tier").get<int>(), 1);
}

TEST(GenerateToolTest, MilpFlagsNodesObjectiveAndNoMilpJsonTelemetry) {
    // 1. --objective nodes with explicit MILP tuning flags
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--pack", satisfactoryFixturePath().string(),
            "--target", "iron-plate=60/min",
            "--objective", "nodes",
            "--simplicity-tol", "10",
            "--milp-node-weight", "6",
            "--milp-timeout-ms", "1000",
            "--milp-gap", "0.5",
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << "stderr:\n" << err.str();
        const auto j = nlohmann::json::parse(out.str());
        EXPECT_EQ(j.at("status").get<std::string>(), "SUCCESS");
        EXPECT_EQ(j.at("objective").get<std::string>(), "nodes");
        EXPECT_NEAR(j.at("simplicity_tolerance").get<double>(), 0.10, 1e-9);
        EXPECT_NEAR(j.at("milp_node_weight").get<double>(), 6.0, 1e-9);
        EXPECT_NE(j.at("milp_solver").get<std::string>(), "DISABLED");
        EXPECT_EQ(j.at("milp_status").get<std::string>(), "OPTIMAL");
        EXPECT_TRUE(j.at("stats").contains("milp_time_ms"));
        EXPECT_TRUE(j.contains("primary_overhead_pct"));
    }

    // 2. --no-milp disables MILP cleanly and defaults to balanced objective
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--pack", satisfactoryFixturePath().string(),
            "--target", "iron-plate=60/min",
            "--no-milp",
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << "stderr:\n" << err.str();
        const auto j = nlohmann::json::parse(out.str());
        EXPECT_EQ(j.at("objective").get<std::string>(), "balanced");
        EXPECT_TRUE(j.at("stats").contains("strict_pruned_recipes"));
        EXPECT_TRUE(j.at("stats").contains("enum_expanded_candidates"));
        EXPECT_TRUE(j.at("stats").contains("recycling_enrichment_recipes"));
        EXPECT_EQ(j.at("milp_solver").get<std::string>(), "DISABLED");
        EXPECT_EQ(j.at("milp_status").get<std::string>(), "SKIPPED");
    }

    // 2c. --no-auto-enum and --param <enum>=auto / default shorthands parse and run cleanly
    {
        const auto tmpDir = std::filesystem::temp_directory_path() / "fp_generate_tool_enum_test";
        std::filesystem::create_directories(tmpDir);
        const auto tmpManifest = tmpDir / "game.json";
        {
            std::ofstream ofs(tmpManifest);
            ofs << R"JSON({
              "schema_version": 4,
              "game": { "id": "cli_enum_test", "name": "CLI Enum Test" },
              "units": { "recipe_time": "s", "default_rate": "s" },
              "option_sets": {
                "purities": {
                  "attrs": { "spd": { "type": "number", "default": 1.0 } },
                  "options": [
                    { "key": "normal", "label": "Normal", "attrs": { "spd": 1.0 } },
                    { "key": "pure",   "label": "Pure",   "attrs": { "spd": 2.0 } }
                  ]
                }
              },
              "parameters": {
                "purity": { "type": "enum", "option_set": "purities", "default": "normal" }
              },
              "profiles": {
                "miner_prof": {
                  "params": ["purity"],
                  "craft_time": "recipe.time / param.purity.spd"
                }
              },
              "resources": [{ "id": "iron_ore", "name": "Iron Ore" }],
              "machines": [{ "id": "miner", "name": "Miner", "profile": "miner_prof" }],
              "recipes": [{
                "id": "mine_iron", "name": "Mine Iron", "time": 2.0,
                "machines": ["miner"], "in": [], "out": [["iron_ore", 1]]
              }]
            })JSON";
        }
        struct Cleanup {
            std::filesystem::path p;
            ~Cleanup() { std::error_code ec; std::filesystem::remove_all(p, ec); }
        } cleanup{tmpDir};

        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--pack", tmpManifest.string(),
            "--target", "iron_ore=2/s",
            "--include-extractors",
            "--objective", "machines",
            "--param", "purity=auto",
            "--no-auto-enum",
            "--trace-cone",
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << "stderr:\n" << err.str();
        const auto j = nlohmann::json::parse(out.str());
        EXPECT_EQ(j.at("status").get<std::string>(), "SUCCESS");
        EXPECT_TRUE(j.at("cone_trace").contains("stratified_hub_resources"));
        ASSERT_FALSE(j.at("active_recipes").empty());
        // With purity=auto under MinimizeMachines, Miner picks pure (2x speed => 2 machines vs 4)
        bool foundPure = false;
        for (const auto& ar : j.at("active_recipes")) {
            if (ar.contains("params") && ar.at("params").contains("purity") &&
                ar.at("params").at("purity").get<std::string>() == "pure") {
                foundPure = true;
            }
        }
        EXPECT_TRUE(foundPure);
    }

    // 2b. Explicit --objective raw still works alongside default balanced
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--pack", satisfactoryFixturePath().string(),
            "--target", "iron-plate=60/min",
            "--objective", "raw",
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << "stderr:\n" << err.str();
        const auto j = nlohmann::json::parse(out.str());
        EXPECT_EQ(j.at("status").get<std::string>(), "SUCCESS");
        EXPECT_EQ(j.at("objective").get<std::string>(), "raw");
    }

    // 3. Invalid MILP flag values return exit code 2
    {
        std::ostringstream out, err;
        EXPECT_EQ(generate_tool::runGenerateCli({
            "--pack", satisfactoryFixturePath().string(),
            "--target", "iron-plate=60/min",
            "--simplicity-tol", "99"
        }, out, err), 2);
        EXPECT_NE(err.str().find("--simplicity-tol"), std::string::npos);
    }
}

TEST(GenerateToolTest, MetricsInspectProjectEvalAndFuzzModes) {
    const std::filesystem::path tmpDir =
        std::filesystem::temp_directory_path() / "fp_gen_tool_eval_fuzz_test";
    std::filesystem::create_directories(tmpDir);
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(p, ec); }
    } cleanup{tmpDir};

    const std::filesystem::path savedFpp = tmpDir / "iron_plate.fpp";
    const std::filesystem::path suitePath = tmpDir / "suite.json";
    const std::filesystem::path baseReport = tmpDir / "base.json";
    const std::filesystem::path afterReport = tmpDir / "after.json";

    // 1. Single-run emits post-solve metrics JSON and saves .fpp
    double singlePower = -1.0;
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--pack", satisfactoryFixturePath().string(),
            "--target", "iron-plate=60/min",
            "--save", savedFpp.string(),
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << "stderr:\n" << err.str();
        const auto j = nlohmann::json::parse(out.str());
        EXPECT_EQ(j.at("status").get<std::string>(), "SUCCESS");
        ASSERT_TRUE(j.contains("metrics") && j.at("metrics").is_array());
        for (const auto& m : j.at("metrics")) {
            if (m.at("id").get<std::string>() == "power") {
                singlePower = m.at("value").get<double>();
            }
        }
        EXPECT_GT(singlePower, 0.0);
        EXPECT_TRUE(std::filesystem::is_regular_file(savedFpp));
    }

    // 2. --inspect-project solves the saved .fpp and matches power & active recipes
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--inspect-project", savedFpp.string(),
            "--pack", satisfactoryFixturePath().string(),
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << "stderr:\n" << err.str();
        const auto j = nlohmann::json::parse(out.str());
        EXPECT_TRUE(j.at("solve_ok").get<bool>());
        EXPECT_GE(j.at("active_recipes").get<size_t>(), 1u);
        double inspectedPower = -1.0;
        for (const auto& m : j.at("metrics")) {
            if (m.at("id").get<std::string>() == "power") {
                inspectedPower = m.at("value").get<double>();
            }
        }
        EXPECT_NEAR(inspectedPower, singlePower, 1e-3);
    }

    // 3. --eval + --baseline comparison on a 2-scenario synthetic suite
    {
        nlohmann::json suite = {
            {"version", 1},
            {"scenarios", nlohmann::json::array({
                {
                    {"id", "sat_iron_plate"},
                    {"pack", satisfactoryFixturePath().string()},
                    {"targets", nlohmann::json::array({"iron-plate=60/min"})},
                    {"assertions", {{"expect_status", "SUCCESS"}, {"max_ghost_nodes", 0}}}
                },
                {
                    {"id", "sat_iron_ingot"},
                    {"pack", satisfactoryFixturePath().string()},
                    {"targets", nlohmann::json::array({"iron-ingot=60/min"})},
                    {"assertions", {{"expect_status", "SUCCESS"}, {"max_ghost_nodes", 0}}}
                }
            })}
        };
        std::ofstream ofs(suitePath);
        ofs << suite.dump(2);
    }
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--eval", suitePath.string(),
            "--out", baseReport.string()
        }, out, err);
        ASSERT_EQ(rc, 0) << "stderr:\n" << err.str() << "\nstdout:\n" << out.str();
        EXPECT_TRUE(std::filesystem::is_regular_file(baseReport));
    }
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--eval", suitePath.string(),
            "--baseline", baseReport.string(),
            "--out", afterReport.string(),
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << "stderr:\n" << err.str();
        const auto j = nlohmann::json::parse(out.str());
        EXPECT_EQ(j.at("passed").get<size_t>(), 2u);
        EXPECT_EQ(j.at("failed").get<size_t>(), 0u);
        EXPECT_EQ(j.at("regressed_vs_baseline").get<size_t>(), 0u);
    }

    // 4. Deterministic --fuzz invariant mode on Satisfactory fixture
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--fuzz", "4",
            "--seed", "7",
            "--pack", satisfactoryFixturePath().string(),
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << "stderr:\n" << err.str() << "\nstdout:\n" << out.str();
        const auto j = nlohmann::json::parse(out.str());
        EXPECT_EQ(j.at("cases").get<int>(), 4);
        EXPECT_EQ(j.at("invariant_failures").get<size_t>(), 0u);
    }
}

TEST(GenerateToolTest, InputPrioritySuffixesSteerGenerationAndValidateErrors) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "fp_gen_tool_prio_test";
    std::filesystem::create_directories(tmpDir);
    const auto packPath = tmpDir / "game.json";
    {
        std::ofstream ofs(packPath);
        ofs << R"JSON({
          "schema_version": 4,
          "game": { "id": "cli_prio_test", "name": "CLI Priority Test" },
          "units": { "recipe_time": "s", "default_rate": "s" },
          "metrics": {
            "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "W" }
          },
          "profiles": {
            "p_direct": { "metrics": { "power": { "per_machine": "10" } } },
            "p_bloat":  { "metrics": { "power": { "per_machine": "2" } } }
          },
          "resources": [
            { "id": "cobble", "name": "Cobblestone" },
            { "id": "prod",   "name": "Product" }
          ],
          "machines": [
            { "id": "m_direct", "name": "Direct", "profile": "p_direct", "speed": 1.0 },
            { "id": "m_bloat",  "name": "Bloat",  "profile": "p_bloat",  "speed": 1.0 }
          ],
          "recipes": [
            { "id": "r_direct", "name": "Direct", "time": 1.0, "machines": ["m_direct"],
              "in": [["cobble", 1.0]], "out": [["prod", 1.0]] },
            { "id": "r_bloat", "name": "Bloat", "time": 6.0, "machines": ["m_bloat"],
              "in": [["cobble", 0.5]], "out": [["prod", 1.0]] }
          ]
        })JSON";
    }

    auto runWithInput = [&](const std::string& inputSpec, std::string& outFirstRec, std::string& outErr) -> int {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--pack", packPath.string(),
            "--strict",
            "--input", inputSpec,
            "--target", "prod=1/s",
            "--json"
        }, out, err);
        outErr = err.str();
        if (rc == 0) {
            const auto j = nlohmann::json::parse(out.str());
            outFirstRec = j.at("active_recipes").at(0).at("recipe_id").get<std::string>();
        }
        return rc;
    };

    std::string rec, errMsg;
    ASSERT_EQ(runWithInput("cobble:normal", rec, errMsg), 0) << errMsg;
    EXPECT_EQ(rec, "r_bloat");

    ASSERT_EQ(runWithInput("cobble:abundant", rec, errMsg), 0) << errMsg;
    EXPECT_EQ(rec, "r_direct");

    ASSERT_EQ(runWithInput("cobble:free", rec, errMsg), 0) << errMsg;
    EXPECT_EQ(rec, "r_direct");

    ASSERT_EQ(runWithInput("cobble=100/s:free", rec, errMsg), 0) << errMsg;
    EXPECT_EQ(rec, "r_direct");

    ASSERT_NE(runWithInput("cobble:bogus", rec, errMsg), 0);
    EXPECT_NE(errMsg.find("invalid priority"), std::string::npos);

    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
}

TEST(GenerateToolTest, EvalSummaryReportsTotalsAndStageTimingDeltas) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "fp_gen_tool_eval_telemetry_test";
    std::filesystem::remove_all(tmpDir);
    std::filesystem::create_directories(tmpDir);
    const TempDirGuard guard{tmpDir};
    const auto packPath = tmpDir / "game.json";
    const auto suitePath = tmpDir / "suite.json";
    const auto basePath = tmpDir / "base.json";
    const auto afterPath = tmpDir / "after.json";
    {
        std::ofstream ofs(packPath);
        ofs << R"JSON({
          "schema_version": 4,
          "game": { "id": "eval_tel_test", "name": "Eval Telemetry Test" },
          "units": { "recipe_time": "s", "default_rate": "s" },
          "resources": [
            { "id": "ore",  "name": "Ore", "raw": true },
            { "id": "prod", "name": "Prod" }
          ],
          "machines": [
            { "id": "m1", "name": "M1", "speed": 1.0 }
          ],
          "recipes": [
            { "id": "r1", "name": "R1", "time": 1.0, "machines": ["m1"],
              "in": [["ore", 1.0]], "out": [["prod", 1.0]] }
          ]
        })JSON";
    }
    {
        std::ofstream ofs(suitePath);
        ofs << R"JSON({
          "version": 1,
          "scenarios": [
            {
              "id": "sc_one",
              "pack": ")JSON" << packPath.string() << R"JSON(",
              "targets": ["prod=1/s"],
              "assertions": { "expect_status": "SUCCESS" }
            }
          ]
        })JSON";
    }

    // 1. Baseline run
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--eval", suitePath.string(),
            "--out", basePath.string()
        }, out, err);
        ASSERT_EQ(rc, 0) << err.str() << "\n" << out.str();
        const std::string text = out.str();
        EXPECT_NE(text.find("Totals: total_nodes="), std::string::npos);
        EXPECT_NE(text.find("tiny_nodes_lt_1e3="), std::string::npos);
        EXPECT_NE(text.find("FALLBACK_TO_LP="), std::string::npos);
        EXPECT_NE(text.find("Stage Timings (sum): lp="), std::string::npos);
        EXPECT_NE(text.find("milp="), std::string::npos);
        EXPECT_NE(text.find("eval="), std::string::npos);
        EXPECT_NE(text.find("synth="), std::string::npos);
    }

    // 2. Second run diffed against --baseline (JSON output)
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--eval", suitePath.string(),
            "--baseline", basePath.string(),
            "--out", afterPath.string(),
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << err.str() << "\n" << out.str();
        const auto j = nlohmann::json::parse(out.str());
        EXPECT_EQ(j.at("total_nodes").get<size_t>(), 1u);
        EXPECT_EQ(j.at("tiny_nodes_lt_1e3").get<size_t>(), 0u);
        EXPECT_EQ(j.at("fallback_to_lp").get<size_t>(), 0u);
        ASSERT_TRUE(j.contains("stage_time_ms"));
        EXPECT_TRUE(j.at("stage_time_ms").contains("lp"));
        EXPECT_TRUE(j.at("stage_time_ms").contains("milp"));
        EXPECT_TRUE(j.at("stage_time_ms").contains("eval"));
        EXPECT_TRUE(j.at("stage_time_ms").contains("synth"));
        ASSERT_TRUE(j.contains("baseline_deltas"));
        EXPECT_EQ(j.at("baseline_deltas").at("matched_scenarios").get<size_t>(), 1u);
        EXPECT_EQ(j.at("baseline_deltas").at("total_nodes_delta").get<int64_t>(), 0);
        EXPECT_TRUE(j.at("baseline_deltas").contains("lp_time_ms_delta"));
        EXPECT_TRUE(j.at("baseline_deltas").contains("milp_time_ms_delta"));
        EXPECT_TRUE(j.at("baseline_deltas").contains("eval_time_ms_delta"));
        EXPECT_TRUE(j.at("baseline_deltas").contains("synth_time_ms_delta"));
        ASSERT_EQ(j.at("scenarios").size(), 1u);
        EXPECT_TRUE(j.at("scenarios").at(0).contains("lp_time_ms"));
        EXPECT_TRUE(j.at("scenarios").at(0).contains("milp_time_ms"));
        EXPECT_TRUE(j.at("scenarios").at(0).contains("eval_time_ms"));
        EXPECT_TRUE(j.at("scenarios").at(0).contains("synthesize_time_ms"));
    }
}

TEST(GenerateToolTest, CoProductAutoTargetSyntaxAndValidation) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "fp_gen_tool_coprod_test";
    std::filesystem::remove_all(tmpDir);
    std::filesystem::create_directories(tmpDir);
    const TempDirGuard guard{tmpDir};
    const auto packPath = tmpDir / "game.json";
    {
        std::ofstream ofs(packPath);
        ofs << R"JSON({
          "schema_version": 4,
          "game": { "id": "cli_coprod_test", "name": "CLI Co-product Test" },
          "units": { "recipe_time": "s", "default_rate": "s" },
          "resources": [
            { "id": "ore",     "name": "Ore",     "raw": true },
            { "id": "acid",    "name": "Acid",    "raw": true },
            { "id": "primary", "name": "Primary" },
            { "id": "salt",    "name": "Salt" },
            { "id": "coprod",  "name": "Co-product" }
          ],
          "machines": [
            { "id": "m", "name": "Machine" }
          ],
          "recipes": [
            { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["m"],
              "in": [["ore", 1.0]], "out": [["primary", 1.0], ["salt", 1.0]] },
            { "id": "refine", "name": "Refine", "time": 1.0, "machines": ["m"],
              "in": [["salt", 1.0], ["acid", 0.2]], "out": [["coprod", 1.0]] }
          ]
        })JSON";
    }

    // 1. JSON mode with primary=1/s + coprod=auto
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--pack", packPath.string(),
            "--target", "primary=1/s",
            "--target", "coprod=auto",
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << err.str() << "\n" << out.str();
        const auto j = nlohmann::json::parse(out.str());
        bool foundCoProd = false;
        for (const auto& pt : j.at("produced_targets")) {
            if (pt.at("resource_id").get<std::string>() == "coprod") {
                foundCoProd = true;
                EXPECT_TRUE(pt.at("is_coproduct").get<bool>());
                EXPECT_NEAR(pt.at("rate_per_s").get<double>(), 1.0, 1e-3);
            }
        }
        EXPECT_TRUE(foundCoProd);
    }

    // 2. Text mode displays [auto]
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--pack", packPath.string(),
            "--target", "primary=1/s",
            "--target", "coprod:auto"
        }, out, err);
        ASSERT_EQ(rc, 0) << err.str() << "\n" << out.str();
        EXPECT_NE(out.str().find("[auto]"), std::string::npos);
    }

    // 3. Auto-only without finite input cap is rejected cleanly
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--pack", packPath.string(),
            "--target", "coprod=auto",
            "--json"
        }, out, err);
        EXPECT_NE(rc, 0);
        const auto j = nlohmann::json::parse(out.str());
        EXPECT_EQ(j.at("status").get<std::string>(), "INVALID_REQUEST");
    }
}

TEST(GenerateToolTest, NoDupLoopsCliFlagAndEvalScenarioSupport) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "fp_gen_tool_dup_loops_test";
    std::filesystem::remove_all(tmpDir);
    std::filesystem::create_directories(tmpDir);
    const TempDirGuard guard{tmpDir};
    const auto packPath = tmpDir / "game.json";
    {
        std::ofstream ofs(packPath);
        ofs << R"JSON({
          "schema_version": 4,
          "game": { "id": "cli_dup_test", "name": "CLI Dup Loop Test" },
          "units": { "recipe_time": "s", "default_rate": "s" },
          "resources": [
            { "id": "sand",  "name": "Sand",  "raw": true },
            { "id": "dust",  "name": "Dust" },
            { "id": "tube",  "name": "Tube" },
            { "id": "plate", "name": "Plate" }
          ],
          "machines": [
            { "id": "m", "name": "Machine" }
          ],
          "recipes": [
            { "id": "crush_sand", "name": "Crush Sand", "time": 1.0, "machines": ["m"],
              "in": [["sand", 1.0]], "out": [["dust", 1.0]] },
            { "id": "make_tube", "name": "Make Tube", "time": 1.0, "machines": ["m"],
              "in": [["dust", 2.0]], "out": [["tube", 1.0]] },
            { "id": "crush_tube", "name": "Crush Tube", "time": 1.0, "machines": ["m"],
              "in": [["tube", 1.0]], "out": [["dust", 3.0]] },
            { "id": "smelt_plate", "name": "Smelt Plate", "time": 1.0, "machines": ["m"],
              "in": [["dust", 1.0]], "out": [["plate", 1.0]] }
          ]
        })JSON";
    }

    auto findUsed = [](const nlohmann::json& j, const std::string& resId) -> double {
        for (const auto& inp : j.at("used_inputs")) {
            if (inp.at("resource_id").get<std::string>() == resId) {
                return inp.at("rate_per_s").get<double>();
            }
        }
        return 0.0;
    };

    // 1. Default CLI allows duplication loop (0 sand)
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--pack", packPath.string(),
            "--target", "plate=2/s",
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << err.str();
        EXPECT_NEAR(findUsed(nlohmann::json::parse(out.str()), "sand"), 0.0, 1e-4);
    }

    // 2. --no-dup-loops bans duplication loop and consumes 2.0 sand/s
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--pack", packPath.string(),
            "--target", "plate=2/s",
            "--no-dup-loops",
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << err.str();
        EXPECT_NEAR(findUsed(nlohmann::json::parse(out.str()), "sand"), 2.0, 1e-3);
    }

    // 3. Eval suite JSON "avoid_duplication_loops": true parses & enforces must_use_inputs
    const auto suitePath = tmpDir / "suite.json";
    {
        std::ofstream ofs(suitePath);
        ofs << R"JSON({
          "version": 1,
          "scenarios": [
            {
              "id": "dup_guarded",
              "pack": ")JSON" << packPath.string() << R"JSON(",
              "targets": ["plate=2/s"],
              "strict": false,
              "avoid_duplication_loops": true,
              "assertions": {
                "expect_status": "SUCCESS",
                "must_use_inputs": ["sand"]
              }
            }
          ]
        })JSON";
    }
    {
        std::ostringstream out, err;
        const int rc = generate_tool::runGenerateCli({
            "--eval", suitePath.string(),
            "--json"
        }, out, err);
        ASSERT_EQ(rc, 0) << err.str() << "\n" << out.str();
        const auto j = nlohmann::json::parse(out.str());
        EXPECT_EQ(j.at("passed").get<size_t>(), 1u);
        EXPECT_EQ(j.at("failed").get<size_t>(), 0u);
    }
}

TEST(GenerateToolTest, ExtendedFuzzExercisesCoProductPrioritiesAndNoDupLoops) {
    const auto tmpDir = std::filesystem::temp_directory_path() / "fp_gen_tool_ext_fuzz_test";
    std::filesystem::remove_all(tmpDir);
    std::filesystem::create_directories(tmpDir);
    const TempDirGuard guard{tmpDir};
    const auto packPath = tmpDir / "game.json";
    {
        std::ofstream ofs(packPath);
        ofs << R"JSON({
          "schema_version": 4,
          "game": { "id": "cli_ext_fuzz", "name": "CLI Extended Fuzz Test" },
          "units": { "recipe_time": "s", "default_rate": "s" },
          "resources": [
            { "id": "ore",     "name": "Ore",     "raw": true },
            { "id": "water",   "name": "Water",   "raw": true },
            { "id": "dust",    "name": "Dust" },
            { "id": "tube",    "name": "Tube" },
            { "id": "primary", "name": "Primary" },
            { "id": "coprod",  "name": "Co-Product" }
          ],
          "machines": [
            { "id": "m", "name": "Machine" }
          ],
          "recipes": [
            { "id": "crush_ore", "name": "Crush Ore", "time": 1.0, "machines": ["m"],
              "in": [["ore", 1.0]], "out": [["dust", 1.0]] },
            { "id": "dup_a", "name": "Dup A", "time": 1.0, "machines": ["m"],
              "in": [["dust", 2.0]], "out": [["tube", 1.0]] },
            { "id": "dup_b", "name": "Dup B", "time": 1.0, "machines": ["m"],
              "in": [["tube", 1.0]], "out": [["dust", 3.0]] },
            { "id": "split", "name": "Split", "time": 1.0, "machines": ["m"],
              "in": [["dust", 2.0], ["water", 1.0]], "out": [["primary", 1.0], ["coprod", 1.0]] },
            { "id": "refine_co", "name": "Refine Co", "time": 1.0, "machines": ["m"],
              "in": [["coprod", 1.0]], "out": [["primary", 1.0]] }
          ]
        })JSON";
    }

    std::ostringstream out, err;
    const int rc = generate_tool::runGenerateCli({
        "--fuzz", "30",
        "--seed", "42",
        "--pack", packPath.string(),
        "--json"
    }, out, err);
    ASSERT_EQ(rc, 0) << err.str() << "\n" << out.str();
    const auto j = nlohmann::json::parse(out.str());
    EXPECT_EQ(j.at("cases").get<size_t>(), 30u);
    EXPECT_EQ(j.at("invariant_failures").get<size_t>(), 0u);

    bool sawRegimeA = false;
    bool sawRegimeB = false;
    bool sawPrioShift = false;
    bool sawNoDupLoops = false;
    for (const auto& rec : j.at("results")) {
        const std::string regime = rec.at("regime").get<std::string>();
        if (regime == "coprod_regime_a") sawRegimeA = true;
        if (regime == "coprod_regime_b") sawRegimeB = true;
        if (rec.at("has_priority_shift").get<bool>()) sawPrioShift = true;
        if (rec.at("avoid_duplication_loops").get<bool>()) sawNoDupLoops = true;
    }
    EXPECT_TRUE(sawRegimeA);
    EXPECT_TRUE(sawRegimeB);
    EXPECT_TRUE(sawPrioShift);
    EXPECT_TRUE(sawNoDupLoops);
}
