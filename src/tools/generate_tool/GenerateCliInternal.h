#ifndef GENERATE_TOOL_GENERATE_CLI_INTERNAL_H
#define GENERATE_TOOL_GENERATE_CLI_INTERNAL_H

#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/data/GameDataV4.h"
#include "core/graph/ProductionGenerator.h"
#include "tools/generate_tool/GenerateCli.h"

namespace generate_tool::detail {

std::string toLowerCopy(std::string_view s);
std::string trimCopy(std::string_view s);
bool splitKeyValue(std::string_view spec, std::string& outKey, std::string& outVal);
bool parseCliParamValue(std::string_view rawVal, gamedata::ParamValue& outVal, std::string& outErr);
std::filesystem::path resolvePackManifestPath(const std::string& rawPath);
std::string formatDouble(double v, int prec = 4);
double toDisplayRate(const gamedata::GamePackage& pkg, std::string_view resId,
                     double canonicalPerSec, gamedata::RateUnit unit);
std::string rateSuffixFor(const gamedata::GamePackage& pkg, std::string_view resId,
                          gamedata::RateUnit unit);

bool writeJsonAtomic(const std::filesystem::path& path, const nlohmann::json& data, std::string& outErr);

bool loadPackWithTiming(
    const std::filesystem::path& manifestPath,
    std::shared_ptr<gamedata::GamePackage>& outPkg,
    double& outLoadMs,
    std::ostream& err);

bool resolveGlobalsFromSpecs(
    const gamedata::GamePackage& pkg,
    const std::vector<std::string>& globalSpecs,
    std::unordered_map<std::string, gamedata::ParamValue>& outStoredGlobals,
    gamedata::ResolvedGlobals& outResolvedGlobals,
    std::ostream& err);

bool buildGeneratorRequestFromArgs(
    const gamedata::GamePackage& pkg,
    const Args& args,
    const gamedata::ResolvedGlobals& resolvedGlobals,
    GeneratorRequest& outReq,
    std::ostream& err);

size_t countTinyActiveNodes(const GeneratorResult& genRes, double threshold = 1e-3);

nlohmann::json metricsToJson(
    const gamedata::GamePackage& pkg,
    const std::vector<gamedata::MetricTotal>& metrics);

std::optional<double> findMetricValue(
    const std::vector<gamedata::MetricTotal>& metrics,
    std::string_view metricId,
    const gamedata::GamePackage* pkg = nullptr,
    std::string* outUnit = nullptr);

int runInspectProject(const Args& args, std::ostream& out, std::ostream& err);
int runEvalSuite(const Args& args, std::ostream& out, std::ostream& err);
int runFuzzMode(const Args& args, std::ostream& out, std::ostream& err);

} // namespace generate_tool::detail

#endif // GENERATE_TOOL_GENERATE_CLI_INTERNAL_H
