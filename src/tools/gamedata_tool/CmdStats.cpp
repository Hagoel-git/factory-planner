#include "tools/gamedata_tool/Commands.h"

#include "common/FilesystemUtils.h"
#include "core/data/GameDataLoader.h"
#include "tools/gamedata_tool/IconToolUtils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iomanip>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace gamedata_tool {

namespace {

using json = nlohmann::ordered_json;

double medianOf(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const size_t n = values.size();
    if (n % 2 == 1) {
        return values[n / 2];
    }
    return 0.5 * (values[n / 2 - 1] + values[n / 2]);
}

double roundMs(double ms) {
    return std::round(ms * 100.0) / 100.0;
}

std::string formatWithCommas(uint64_t value) {
    std::string raw = std::to_string(value);
    std::string out;
    out.reserve(raw.size() + raw.size() / 3);
    for (size_t i = 0; i < raw.size(); ++i) {
        if (i > 0 && (raw.size() - i) % 3 == 0) {
            out.push_back(',');
        }
        out.push_back(raw[i]);
    }
    return out;
}

std::vector<std::pair<std::string, size_t>> sortedByCountDesc(const std::map<std::string, size_t>& m) {
    std::vector<std::pair<std::string, size_t>> vec(m.begin(), m.end());
    std::sort(vec.begin(), vec.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    return vec;
}

} // namespace

int runStats(const Args& args, std::ostream& out, std::ostream& err) {
    const std::filesystem::path pkgPath = pathFromUtf8(args.target);
    const int repeat = std::max(1, args.repeat);

    gamedata::GamePackage pkg;
    gamedata::LoadReport lastReport;
    std::vector<double> totalSamples;
    std::vector<double> parseSamples;
    std::vector<double> compileSamples;
    totalSamples.reserve(static_cast<size_t>(repeat));
    parseSamples.reserve(static_cast<size_t>(repeat));
    compileSamples.reserve(static_cast<size_t>(repeat));

    for (int i = 0; i < repeat; ++i) {
        gamedata::GamePackage runPkg;
        gamedata::LoadReport runReport;
        if (!gamedata::loadGamePackage(pkgPath, runPkg, runReport, args.ignore_errors)) {
            if (!runReport.errors.empty()) {
                err << "error: failed to load package: " << runReport.errors.front().formatted << "\n";
            } else {
                err << "error: failed to load package '" << args.target << "'\n";
            }
            return runReport.fatal ? kExitFatal : kExitError;
        }
        totalSamples.push_back(runReport.timing_ms.total);
        parseSamples.push_back(runReport.timing_ms.parse);
        compileSamples.push_back(runReport.timing_ms.compile);
        pkg = std::move(runPkg);
        lastReport = std::move(runReport);
    }

    const double medianTotalMs = medianOf(totalSamples);
    const double medianParseMs = medianOf(parseSamples);
    const double medianCompileMs = medianOf(compileSamples);

    // Distributions (deterministic std::map ordering)
    std::map<std::string, size_t> recipesByCategory;
    std::map<std::string, size_t> recipesByMachine;
    std::map<std::string, size_t> recipesByProfile;

    for (const auto& r : pkg.recipes) {
        const std::string catKey = r.category.has_value() ? *r.category : "(explicit)";
        ++recipesByCategory[catKey];
        for (const auto& mid : r.compatible_machine_ids) {
            ++recipesByMachine[mid];
        }
        for (const auto& pid : r.compatible_profile_ids) {
            ++recipesByProfile[pid];
        }
    }

    // Parameters, metrics, and profiles in use
    std::set<std::string> profilesInUse;
    for (const auto& m : pkg.machines) {
        profilesInUse.insert(m.profile);
    }
    std::set<std::string> parametersInUse;
    std::set<std::string> metricsInUse;
    for (const auto& prof : pkg.profiles) {
        if (!profilesInUse.count(prof.id)) continue;
        for (const auto& pid : prof.params) {
            parametersInUse.insert(pid);
        }
        for (const auto& mid : prof.metric_order) {
            metricsInUse.insert(mid);
        }
    }
    for (const auto& r : pkg.recipes) {
        for (const auto& mid : r.overrides.metric_order) {
            metricsInUse.insert(mid);
        }
        for (const auto& p : r.in) {
            if (p.resource_param.has_value()) parametersInUse.insert(*p.resource_param);
        }
        for (const auto& p : r.out) {
            if (p.resource_param.has_value()) parametersInUse.insert(*p.resource_param);
        }
    }

    // File byte totals & recipes per shard file (sorted deterministically)
    std::vector<gamedata::LoadedFileInfo> files = lastReport.loaded_files;
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        return a.path < b.path;
    });
    uint64_t totalJsonBytes = 0;
    for (const auto& f : files) {
        totalJsonBytes += f.bytes;
    }

    const PackageIconCoverage icons = computePackageIconCoverage(pkg);

    size_t profilesWithNodeView = 0;
    size_t profilesWithIconParam = 0;
    size_t profilesWithIconBadge = 0;
    for (const auto& prof : pkg.profiles) {
        if (prof.node_view.is_present) ++profilesWithNodeView;
        if (prof.icon_param.has_value()) ++profilesWithIconParam;
        if (!prof.icon_badges.empty()) ++profilesWithIconBadge;
    }
    size_t machinesWithIconParam = 0;
    size_t machinesWithIconBadge = 0;
    for (const auto& mach : pkg.machines) {
        if (pkg.effectiveMachineIconParam(mach).has_value()) ++machinesWithIconParam;
        if (!pkg.effectiveMachineIconBadges(mach).empty()) ++machinesWithIconBadge;
    }

    if (args.json_output) {
        json doc;
        doc["package"] = args.target;
        doc["game"] = {
            {"id", pkg.game.id},
            {"name", pkg.game.name},
            {"data_version", pkg.game.data_version}
        };
        doc["counts"] = {
            {"files", files.size()},
            {"resource_kinds", pkg.resource_kinds.size()},
            {"resources", pkg.resources.size()},
            {"ui_icons", pkg.ui_icons.size()},
            {"option_sets", pkg.option_sets.size()},
            {"tables", pkg.tables.size()},
            {"globals", pkg.globals.size()},
            {"parameters", pkg.parameters.size()},
            {"metrics", pkg.metrics.size()},
            {"profiles", pkg.profiles.size()},
            {"machines", pkg.machines.size()},
            {"recipes", pkg.recipes.size()}
        };
        doc["json_bytes"] = totalJsonBytes;

        json filesJson = json::array();
        for (const auto& f : files) {
            filesJson.push_back({
                {"path", f.path},
                {"bytes", f.bytes},
                {"recipes", f.recipes}
            });
        }
        doc["files"] = std::move(filesJson);

        auto mapToJson = [](const std::map<std::string, size_t>& m) {
            json obj = json::object();
            for (const auto& [k, v] : m) {
                obj[k] = v;
            }
            return obj;
        };
        doc["recipes_by_category"] = mapToJson(recipesByCategory);
        doc["recipes_by_machine"] = mapToJson(recipesByMachine);
        doc["recipes_by_profile"] = mapToJson(recipesByProfile);

        doc["in_use"] = {
            {"profiles", std::vector<std::string>(profilesInUse.begin(), profilesInUse.end())},
            {"parameters", std::vector<std::string>(parametersInUse.begin(), parametersInUse.end())},
            {"metrics", std::vector<std::string>(metricsInUse.begin(), metricsInUse.end())}
        };

        doc["icons"] = {
            {"mode", icons.mode},
            {"resources", {{"present", icons.resources_present}, {"waived", icons.resources_waived}, {"total", icons.resources_total}}},
            {"machines", {{"present", icons.machines_present}, {"waived", icons.machines_waived}, {"total", icons.machines_total}}},
            {"options", {{"present", icons.options_present}, {"waived", icons.options_waived}, {"total", icons.options_total}}},
            {"ui", {{"present", icons.ui_icons_present}, {"waived", icons.ui_icons_waived}, {"total", icons.ui_icons_total}}},
            {"optional_variants", {{"present", icons.optional_variants_present}, {"total", icons.optional_variants_total}}}
        };

        doc["ui"] = {
            {"profiles_with_node_view", profilesWithNodeView},
            {"profiles_with_icon_param", profilesWithIconParam},
            {"profiles_with_icon_badge", profilesWithIconBadge},
            {"machines_with_icon_param", machinesWithIconParam},
            {"machines_with_icon_badge", machinesWithIconBadge},
            {"recipe_picker", {
                {"present", pkg.recipe_picker.is_present},
                {"custom_tabs", pkg.recipe_picker.tabs.custom_tabs.size()},
                {"filters", pkg.recipe_picker.filters.size()},
                {"row_meta", pkg.recipe_picker.row_meta.size()},
                {"sorts", pkg.recipe_picker.sorts.size()}
            }},
            {"totals_sections", {
                {"explicit", pkg.has_totals_sections},
                {"count", pkg.totals_sections.size()}
            }},
            {"panels", pkg.panels.size()}
        };

        doc["timing_ms"] = {
            {"repeat", repeat},
            {"total", roundMs(medianTotalMs)},
            {"parse", roundMs(medianParseMs)},
            {"compile", roundMs(medianCompileMs)}
        };

        out << doc.dump(2) << "\n";
        return kExitOk;
    }

    // Human output
    out << "Package: " << pkg.game.name << " (" << pkg.game.id;
    if (!pkg.game.data_version.empty()) {
        out << " " << pkg.game.data_version;
    }
    out << ")\n";
    out << "JSON:    " << formatWithCommas(totalJsonBytes) << " bytes across "
        << files.size() << (files.size() == 1 ? " file" : " files") << "\n";

    out << "Timing";
    if (repeat > 1) {
        out << " (median of " << repeat << " loads)";
    }
    out << ": " << std::fixed << std::setprecision(2)
        << medianTotalMs << " ms total"
        << " (parse " << medianParseMs << " ms, compile " << medianCompileMs << " ms)\n";

    out << "\nEntities:\n";
    out << "  resource_kinds: " << formatWithCommas(pkg.resource_kinds.size()) << "\n";
    out << "  resources:      " << formatWithCommas(pkg.resources.size()) << "\n";
    if (!pkg.ui_icons.empty()) {
        out << "  ui_icons:       " << formatWithCommas(pkg.ui_icons.size()) << "\n";
    }
    out << "  option_sets:    " << formatWithCommas(pkg.option_sets.size()) << "\n";
    out << "  tables:         " << formatWithCommas(pkg.tables.size()) << "\n";
    out << "  globals:        " << formatWithCommas(pkg.globals.size()) << "\n";
    out << "  parameters:     " << formatWithCommas(pkg.parameters.size())
        << " (" << parametersInUse.size() << " in use)\n";
    out << "  metrics:        " << formatWithCommas(pkg.metrics.size())
        << " (" << metricsInUse.size() << " in use)\n";
    out << "  profiles:       " << formatWithCommas(pkg.profiles.size())
        << " (" << profilesInUse.size() << " in use)\n";
    out << "  machines:       " << formatWithCommas(pkg.machines.size()) << "\n";
    out << "  recipes:        " << formatWithCommas(pkg.recipes.size()) << "\n";

    auto printTopSection = [&](const char* title, const std::map<std::string, size_t>& dist, size_t cap = 15) {
        if (dist.empty()) return;
        out << "\n" << title << " (" << dist.size() << "):\n";
        auto sorted = sortedByCountDesc(dist);
        const size_t show = std::min(sorted.size(), cap);
        for (size_t i = 0; i < show; ++i) {
            out << "  " << std::left << std::setw(28) << sorted[i].first << " "
                << formatWithCommas(sorted[i].second) << "\n";
        }
        if (sorted.size() > show) {
            out << "  ... " << (sorted.size() - show) << " more\n";
        }
    };

    printTopSection("Recipes by category", recipesByCategory);
    printTopSection("Recipes by profile", recipesByProfile);
    printTopSection("Recipes by machine", recipesByMachine);

    out << "\nFiles:\n";
    for (const auto& f : files) {
        out << "  " << std::left << std::setw(32) << f.path << " "
            << formatWithCommas(f.bytes) << " B, "
            << formatWithCommas(f.recipes) << " recipes\n";
    }

    out << "\nIcons (mode: " << icons.mode << "):\n";
    if (icons.mode == "none") {
        out << "  none (using fallback icons)\n";
    } else {
        auto printCoverageLine = [&](const char* label, size_t present, size_t waived, size_t total) {
            out << "  " << label << present << "/" << total;
            if (waived > 0) {
                out << " (" << waived << " waived)";
            }
            out << "\n";
        };
        printCoverageLine("resources: ", icons.resources_present, icons.resources_waived, icons.resources_total);
        printCoverageLine("machines:  ", icons.machines_present, icons.machines_waived, icons.machines_total);
        if (icons.options_total > 0) {
            printCoverageLine("options:   ", icons.options_present, icons.options_waived, icons.options_total);
        }
        if (icons.ui_icons_total > 0) {
            printCoverageLine("ui:        ", icons.ui_icons_present, icons.ui_icons_waived, icons.ui_icons_total);
        }
        if (icons.optional_variants_total > 0) {
            out << "  variants:  " << icons.optional_variants_present << "/"
                << icons.optional_variants_total << " (optional)\n";
        }
    }

    const bool hasAnyUiExtensions =
        profilesWithNodeView > 0 || profilesWithIconParam > 0 || profilesWithIconBadge > 0 ||
        machinesWithIconParam > 0 || machinesWithIconBadge > 0 ||
        pkg.recipe_picker.is_present || pkg.has_totals_sections || !pkg.panels.empty();
    if (hasAnyUiExtensions) {
        out << "\nUI extensions:\n";
        out << "  node_view:       " << profilesWithNodeView << "/" << pkg.profiles.size() << " profiles\n";
        out << "  icon_param:      " << machinesWithIconParam << "/" << pkg.machines.size() << " machines ("
            << profilesWithIconParam << " profiles)\n";
        out << "  icon_badge:      " << machinesWithIconBadge << "/" << pkg.machines.size() << " machines ("
            << profilesWithIconBadge << " profiles)\n";
        if (pkg.recipe_picker.is_present) {
            out << "  recipe_picker:   " << pkg.recipe_picker.tabs.custom_tabs.size() << " custom tabs, "
                << pkg.recipe_picker.filters.size() << " filters, "
                << pkg.recipe_picker.row_meta.size() << " row_meta, "
                << pkg.recipe_picker.sorts.size() << " sorts\n";
        }
        if (pkg.has_totals_sections) {
            out << "  totals_sections: " << pkg.totals_sections.size() << " sections\n";
        }
        if (!pkg.panels.empty()) {
            out << "  panels:          " << pkg.panels.size() << " standalone panel"
                << (pkg.panels.size() == 1 ? "" : "s") << "\n";
        }
    }

    return kExitOk;
}

} // namespace gamedata_tool
