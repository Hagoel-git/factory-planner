#ifndef GENERATE_TOOL_GENERATE_CLI_H
#define GENERATE_TOOL_GENERATE_CLI_H

#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace generate_tool {

struct Args {
    bool show_help = false;
    bool show_version = false;

    std::string pack_path;
    std::vector<std::string> targets;           // <res>=<rate>[/<unit>]
    std::vector<std::string> inputs;            // <res>[=<limit>[/<unit>]]
    bool strict = false;                        // --strict (auto_raw_inputs = false)
    std::string objective = "balanced";         // balanced|raw|machines|nodes|byproducts|metric:<id>
    std::string byproduct = "allow";            // allow|strict|forbid
    std::optional<double> simplicity_tol_pct;   // --simplicity-tol <pct> (0..50)
    std::optional<double> milp_node_weight;     // --milp-node-weight <lambda>
    std::optional<int> milp_timeout_ms;         // --milp-timeout-ms <ms>
    std::optional<double> milp_gap_pct;         // --milp-gap <pct>
    bool no_milp = false;                       // --no-milp (pure LP baseline)
    bool no_auto_enum = false;                  // --no-auto-enum (disable automatic tier enum expansion)
    std::vector<std::string> globals;           // <id>=<val>
    std::vector<std::string> filters;           // <id>=<val>
    std::vector<std::string> params;            // <id>=<val>
    std::vector<std::string> blacklist_recipes;
    std::vector<std::string> blacklist_machines;
    std::vector<std::string> blacklist_inputs;
    bool include_extractors = false;
    bool no_sinks = false;
    bool trace_cone = false;
    bool json_output = false;
    bool verbose = false;
    std::string save_path;
};

struct ParseResult {
    bool ok = true;
    int exit_code = 0;
    std::string error;
    Args args;
};

ParseResult parseArgs(const std::vector<std::string>& argv);

void printHelp(std::ostream& out);

// Executes the generate CLI and returns an exit code:
//   0 = Success (or --help / --version)
//   1 = Infeasible
//   2 = Argument / load / invalid request / error
int runGenerateCli(const std::vector<std::string>& argv, std::ostream& out, std::ostream& err);

} // namespace generate_tool

#endif // GENERATE_TOOL_GENERATE_CLI_H
