#ifndef GENERATE_TOOL_GENERATE_CLI_H
#define GENERATE_TOOL_GENERATE_CLI_H

#include <cstdint>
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
    bool no_dup_loops = false;                  // --no-dup-loops (Auto-Raw Farkas duplication-loop guard)
    std::vector<std::string> globals;           // <id>=<val>
    std::vector<std::string> filters;           // <id>=<val>
    std::vector<std::string> params;            // <id>=<val>
    std::vector<std::string> blacklist_recipes;
    std::vector<std::string> blacklist_machines;
    std::vector<std::string> blacklist_inputs;
    std::vector<std::string> forbid_excess_resources; // --forbid-excess <res_id>
    bool include_extractors = false;
    bool no_sinks = false;
    bool trace_cone = false;
    bool json_output = false;
    bool verbose = false;
    std::string save_path;

    // Evaluation, project inspection & UVM-style invariant fuzzing modes
    std::string inspect_project_path;           // --inspect-project <file.fpp>
    std::string eval_suite_path;                // --eval <suite.json>
    std::string packs_dir;                      // --packs-dir <dir> (used by --eval)
    std::string baseline_path;                  // --baseline <prev.json> (used by --eval)
    std::string out_path;                       // --out <report.json> (used by --eval / --fuzz)
    std::string eval_only;                      // --only <substr> (filter scenario IDs in --eval)
    std::optional<int> fuzz_count;              // --fuzz <N>
    uint64_t fuzz_seed = 42;                    // --seed <S>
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
//   1 = Infeasible (or eval/fuzz invariant failure)
//   2 = Argument / load / invalid request / error
int runGenerateCli(const std::vector<std::string>& argv, std::ostream& out, std::ostream& err);

} // namespace generate_tool

#endif // GENERATE_TOOL_GENERATE_CLI_H
