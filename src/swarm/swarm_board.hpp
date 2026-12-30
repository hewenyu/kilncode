#pragma once
#include "core/types.hpp"

namespace kilncode {

struct BoardOptions {
    std::string subcommand;
    std::vector<fs::path> repos;
    std::string name;
    std::string task;
    std::string controller;
    std::string token;
    std::string permission;
    std::string executor;
    std::string executor_effort;
    std::string units_json;
    std::string units_file;
    std::vector<std::string> units;
    std::string note;
    int slots = 0;
    int approval_timeout = 0;
    int limit = 20;
    bool all = false;
    bool keep_open = false;
    bool show = false;
    bool json = false;
    std::vector<std::string> args;
};

// Machine-wide or workspace-local discovery of commanderless swarm boards.
// When reap == false, performs strictly zero disk writes.
Json discover_swarms(const Paths& paths, bool all = true, bool reap = false, size_t* omitted = nullptr);

// Resolve a commanderless swarm board by exact session_id across all workspaces first,
// then unique display name (preferring current workspace if unambiguous).
std::optional<Json> find_swarm_board(const Paths& paths, const std::string& id_or_name,
                                     bool reap = false);

inline bool unit_finished(std::string_view status) {
    return status == "done" || status == "error" || status == "not_started" ||
           status == "interrupted" || status == "missing";
}

// Produce a strictly sanitized, bounded public read-only view of a board snapshot.
// Never exposes lease_token_hash, secrets, provider_opaque, socket, or pid.
Json sanitize_swarm_public(const Json& raw, const Settings* scrubber = nullptr,
                           size_t report_limit = 20, bool include_pending_ids = true);

// Shared by board list/read and /boards. Expects the sanitized public snapshot.
void print_board_line(const Json& board);

// Resume a commanderless swarm board when invoked via `kilncode resume <session_id>`.
int resume_swarm_board(const Paths& base_paths, const std::string& id_or_name,
                       const std::string& task, const std::string& cli_permission,
                       const std::string& cli_executor, const std::string& cli_executor_effort,
                       int slots, bool json_out);

// CLI entry point for `kilncode board <subcommand> ...`.
int swarm_board_cli(const Paths& base_paths, BoardOptions opt);

} // namespace kilncode
