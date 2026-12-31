#include "corps/tool_batch.hpp"
#include "corps/commander.hpp"
#include "swarm/swarm_board.hpp"
#include "tui/screen.hpp"
#include <algorithm>
#include <future>
#include <iostream>
#include <optional>
#include <system_error>

namespace kilncode {
namespace {

std::string extract_tool_target(const Settings& cfg, const Json& args, bool unit_active,
                                bool batch) {
    if (unit_active || batch || !args.is_object()) return {};
    for (auto field : {"pattern", "glob", "path", "command", "cmd", "to", "corps_id"}) {
        if (args.contains(field) && args.at(field).is_string() &&
            !args.at(field).get_ref<const std::string&>().empty())
            return cfg.clean(args.at(field).get<std::string>());
    }
    if (args.contains("session_id") && args.at("session_id").is_number_integer())
        return "#" + std::to_string(args.at("session_id").get<int64_t>());
    return {};
}

Json board_for_tool(const Json& raw, const Settings& cfg, size_t limit, size_t budget) {
    auto board = sanitize_swarm_public(raw, &cfg, limit, /*include_pending_ids=*/false);
    auto& reports = board.at("reports");
    const auto total =
        board.value("completed_workers", size_t{}) + board.value("failed_workers", size_t{});
    board["reports_omitted"] = total - reports.size();
    board["changes_omitted"] = board.at("changes_count").get<size_t>() - board.at("changes").size();
    if (dump(board).size() <= budget) return board;

    board["changes_omitted"] = board.at("changes_count");
    board["changes"].clear();
    if (dump(board).size() <= budget) return board;
    for (auto& report : reports) {
        auto& paths = report.at("changes");
        report["changes_omitted"] = report.value("changes_omitted", size_t{}) + paths.size();
        paths.clear();
    }
    if (dump(board).size() <= budget) return board;

    auto recent = std::move(reports);
    reports = Json::array();
    board["reports_omitted"] = total;
    const auto latest = recent.empty() ? 0 : dump(recent.back()).size() + 1;
    if (dump(board).size() + latest > budget) {
        board["compact"] = true;
        board["active_units_omitted"] = board.at("active_units").size();
        board["active_units"].clear();
        for (auto field :
             {"executor", "executor_model", "root", "goal", "label", "progress_summary"})
            board.erase(field);
    }
    size_t used = dump(board).size();
    for (auto it = recent.rbegin(); it != recent.rend(); ++it) {
        used += dump(*it).size() + 1;
        if (used > budget) break;
        reports.push_back(std::move(*it));
    }
    std::reverse(reports.begin(), reports.end());
    board["reports_omitted"] = total - reports.size();
    return board;
}

Result run_corps_list(const Settings& cfg, const Json& a) {
    auto rows = discover(cfg.paths, a.value("all", false), /*reap=*/false);
    Json page = Json::array();
    size_t used = 2;
    for (size_t i = a.value("offset", size_t{1}) - 1; i < rows.size(); ++i) {
        auto& row = rows[i];
        Json item = {{"corps_id", row.at("corps_id")},
                     {"label", row.at("label")},
                     {"root", one_line(row.at("root").get<std::string>(), 512)},
                     {"status", row.at("status")},
                     {"online", row.at("online")},
                     {"permission_mode", row.at("permission_mode")},
                     {"task", one_line(row.value("task", ""), 320)},
                     {"summary", one_line(row.value("summary", ""), 320)},
                     {"active_unit_count", row.at("active_units").size()},
                     {"changed_files", row.at("changes").size()}};
        used += dump(item).size() + 1;
        if (used > output_limit - 128) {
            if (!page.empty()) page.back()["next_offset"] = i + 1;
            break;
        }
        page.push_back(std::move(item));
    }
    return {dump(page)};
}

Result run_corps_inspect(const Settings& cfg, const Json& a) {
    auto target = find_corps(cfg.paths, a.at("corps_id"), false, /*reap=*/false);
    auto file = fs::path(target.at("socket").get<std::string>()).parent_path().parent_path() /
                "sessions" / (a.value("corps_id", "") + ".jsonl");
    for (auto field : {"socket", "pending_approvals", "reply_pending", "candidates"})
        target.erase(field);
    target["turns"] = tail_turns(lines(file, LineLock::Session), a.value("limit", 5));
    for (auto field :
         {"last_units", "turns", "changes", "active_units", "territory", "routing"}) {
        if (dump(target).size() <= output_limit) break;
        target["omitted"].push_back(field);
        target.erase(field);
    }
    if (dump(target).size() > output_limit)
        throw Error("snapshot too large; inspect with kilncode status");
    return {dump(target)};
}

Result run_board_read(const Settings& cfg, const Json& a) {
    const auto limit = a.value("limit", size_t{10});
    if (a.contains("target")) {
        if (a.contains("offset")) throw Error("offset applies only to board lists");
        const auto target = a.at("target").get<std::string>();
        if (target.empty()) throw Error("target must not be empty");
        auto found = find_swarm_board(cfg.paths, target, /*reap=*/false);
        if (!found) throw Error("unknown swarm board: " + target);
        try {
            return {dump(board_for_tool(*found, cfg, limit, output_limit))};
        } catch (const Json::exception&) {
            throw Error("damaged swarm board metadata: " + target);
        }
    }
    size_t omitted = 0;
    auto raw_rows = discover_swarms(cfg.paths, a.value("all", false), /*reap=*/false, &omitted);
    std::vector<Json> rows;
    rows.reserve(raw_rows.size());
    for (auto& row : raw_rows) {
        try {
            (void)sanitize_swarm_public(row, nullptr, limit, /*include_pending_ids=*/false);
            rows.push_back(std::move(row));
        } catch (const Json::exception&) {
            ++omitted;
        }
    }
    auto active = [](const Json& row) {
        const auto state = row.contains("board_state") && row.at("board_state").is_string()
                               ? row.at("board_state").get<std::string>()
                               : std::string("open");
        return state == "open" || state == "running";
    };
    auto updated_of = [](const Json& row) {
        return row.contains("updated_ms") && row.at("updated_ms").is_number_integer()
                   ? row.at("updated_ms").get<int64_t>()
                   : int64_t{};
    };
    std::sort(rows.begin(), rows.end(), [&](const Json& x, const Json& y) {
        if (active(x) != active(y)) return active(x);
        auto tx = updated_of(x), ty = updated_of(y);
        if (tx != ty) return tx > ty;
        return x.at("session_id") < y.at("session_id");
    });

    const auto offset = a.value("offset", size_t{1});
    Json page = {{"boards", Json::array()}, {"total", rows.size()}, {"offset", offset},
                 {"next_offset", rows.size()}, {"boards_omitted", rows.size()}};
    if (omitted) page["invalid_boards_omitted"] = omitted;
    const auto budget = output_limit - dump(page).size();
    size_t used = 0;
    size_t index = std::min(offset - 1, rows.size());
    for (; index < rows.size(); ++index) {
        Json board;
        try {
            board = board_for_tool(rows[index], cfg, limit, budget);
        } catch (const Json::exception&) {
            ++omitted;
            continue;
        }
        used += dump(board).size() + (page["boards"].empty() ? 0 : 1);
        if (used > budget) break;
        page["boards"].push_back(std::move(board));
    }
    page["boards_omitted"] = rows.size() - index;
    if (omitted) page["invalid_boards_omitted"] = omitted;
    if (index < rows.size())
        page["next_offset"] = index + 1;
    else
        page.erase("next_offset");
    return {dump(page)};
}

} // namespace

bool is_parallel_read_only_tool(std::string_view name) {
    return name == "read_file" || name == "search_files" || name == "corps_list" ||
           name == "corps_inspect" || name == "board_read";
}

std::string finalize_tool_content(const Settings& cfg, std::string content) {
    content = cfg.clean(std::move(content));
    if (content.size() > output_limit && Json::accept(content)) {
        // Escaping a prefix inside the preview can nearly double its wire size.
        size_t end = std::min<size_t>(16384, content.size());
        for (;;) {
            while (end && (static_cast<unsigned char>(content[end]) & 0xc0) == 0x80)
                --end;
            auto envelope = dump({{"truncated", true},
                                  {"bytes", content.size()},
                                  {"preview", content.substr(0, end)}});
            if (envelope.size() <= output_limit) {
                content = std::move(envelope);
                break;
            }
            end -= std::min(end, envelope.size() - output_limit);
        }
    }
    return clip_middle(content, output_limit);
}

// Keep individual calls in the protocol and journal. Only the validated work, hooks,
// approval and worker lifetime are shared, exactly as for one explicit units array.
std::vector<Result> dispatch_wave(ToolDispatcher& tools, const Json& calls, const Json& schemas,
                                  size_t limit) {
    const std::string hint = "Send a single spawn_unit with a units array of independent tasks "
                             "within the slot limit, separately from other tools.";
    const auto reject = [&](const std::string& reason) {
        return std::vector<Result>(calls.size(), {reason + ". " + hint, "error"});
    };
    for (const auto& call : calls) {
        const auto& task = call.at("arguments");
        if (call.at("name") != "spawn_unit" || !task.is_object() || task.contains("units"))
            return reject("Mixed or nested calls not started");
    }
    if (calls.size() > limit)
        return reject("max_concurrent_units exceeded, limit " + std::to_string(limit));
    Json units = Json::array();
    std::vector<std::string> ids;
    for (const auto& call : calls) {
        units.push_back(call.at("arguments"));
        ids.push_back(call.at("id"));
    }
    auto result = tools.dispatch({{"name", "spawn_unit"}, {"arguments", {{"units", units}}}},
                                 schemas, std::move(ids));
    auto wave = Json::parse(result.content, nullptr, false);
    if (!wave.contains("wave") || !wave.contains("reports") || !wave.contains("messages") ||
        wave.at("reports").size() != calls.size()) {
        if (result.status == "error" && !result.changed)
            result.content = hint + " " + result.content;
        return std::vector<Result>(calls.size(), result);
    }
    std::vector<Result> results;
    for (const auto& member : wave.at("reports")) {
        Json report = {{"wave", wave.at("wave")}, {"wave_size", calls.size()},
                       {"reports", Json::array({member})}, {"messages", Json::array()}};
        for (const auto& message : wave.at("messages"))
            if (message.contains("from") && message.at("from") == member.at("name"))
                report["messages"].push_back(message);
        if (wave.contains("messages_omitted"))
            report["messages_omitted"] = wave.at("messages_omitted");
        bool changed = !member.value("changes", Json::array()).empty() ||
                       member.value("changes_count", 0) > 0;
        results.push_back(
            {encode_wave_report(report), member.value("ok", false) ? "ok" : "error", changed});
    }
    return results;
}

bool Corps::is_parallel_read_only_call(const Json& call, const Json& schemas) const {
    const auto name = call.value("name", "");
    if (!is_parallel_read_only_tool(name)) return false;
    if (unit_.active() && name != "read_file" && name != "search_files") return false;
    if (plugins_.find(name) != nullptr) return false;
    if (!plugins_.hooks("pre_tool").empty() || !plugins_.hooks("post_tool").empty()) return false;
    if (!call.contains("arguments") || !call.at("arguments").is_object()) return false;
    const auto& args = call.at("arguments");
    if (opt_.swarm && args.contains("verify_wave")) return false;
    auto entry = std::find_if(schemas.begin(), schemas.end(),
                              [&](const auto& spec) { return spec.at("name") == name; });
    if (entry == schemas.end()) return false;
    try {
        ToolDispatcher::validate(entry->at("parameters"), args, "arguments", true);
    } catch (const std::exception&) {
        return false;
    }
    if (cfg_.permission != PermissionMode::Full && !gate_.whitelisted(name, args)) return false;
    return true;
}

Result Corps::invoke_parallel_read_only(const std::string& name, const Json& args,
                                        Harness::ReadCommit& read_commit) {
    if (name == "read_file") return files_.read(args, &read_commit);
    if (name == "search_files") {
        SearchRequest req;
        req.pattern = args.value("pattern", std::string{});
        req.glob = args.value("glob", std::string{});
        req.path = args.value("path", std::string("."));
        if (req.path.empty()) req.path = ".";
        req.case_insensitive = args.value("case_insensitive", false);
        req.max_results = args.value("max_results", 100);
        return {files_.search_files(req)};
    }
    if (name == "corps_list") return run_corps_list(cfg_, args);
    if (name == "corps_inspect") return run_corps_inspect(cfg_, args);
    if (name == "board_read") return run_board_read(cfg_, args);
    throw Error("unsupported parallel read-only tool: " + name);
}

bool ReadPrefetchMap::try_emplace(std::string call_id, std::string name, Json arguments,
                                  std::function<ParallelToolExecResult()> task) {
    if (call_id.empty() || !task) return false;
    std::lock_guard<std::mutex> lock(mu_);
    if (entries_.size() >= kMaxEntries || entries_.contains(call_id)) return false;
    try {
        auto fut = std::async(std::launch::async, std::move(task));
        entries_.emplace(std::move(call_id),
                         Entry{std::move(name), std::move(arguments), std::move(fut)});
        return true;
    } catch (const std::system_error&) {
        return false;
    }
}

std::optional<std::future<ParallelToolExecResult>>
ReadPrefetchMap::take(const std::string& call_id, const std::string& name, const Json& arguments) {
    std::optional<Entry> entry;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(call_id);
        if (it == entries_.end()) return std::nullopt;
        entry.emplace(std::move(it->second));
        entries_.erase(it);
    }
    if (entry->name == name && entry->arguments == arguments)
        return std::move(entry->future);
    if (entry->future.valid()) {
        try {
            (void)entry->future.get();
        } catch (...) {
        }
    }
    return std::nullopt;
}

void ReadPrefetchMap::drain_and_clear() {
    std::unordered_map<std::string, Entry> pending;
    {
        std::lock_guard<std::mutex> lock(mu_);
        pending.swap(entries_);
    }
    for (auto& [id, entry] : pending) {
        (void)id;
        if (entry.future.valid()) {
            try {
                (void)entry.future.get();
            } catch (...) {
            }
        }
    }
}

ParallelToolExecResult Corps::run_parallel_read_only(const std::string& name, const Json& args) {
    ParallelToolExecResult out;
    const auto task_start = Clock::now();
    try {
        out.result = invoke_parallel_read_only(name, args, out.read_commit);
    } catch (const Cancelled& e) {
        out.cancelled = true;
        out.cancel_reason = e.what();
    } catch (const std::exception& e) {
        out.result = Result{clip(cfg_.clean(e.what())), "error"};
    } catch (...) {
        out.result = Result{"unknown tool error", "error"};
    }
    out.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          Clock::now() - task_start)
                          .count();
    return out;
}

void Corps::execute_tool_calls(const Json& calls, const Json& schemas, const ModelProfile& used,
                               bool batch, const ToolTrackFn& track, ReadPrefetchMap* prefetch) {
    if (batch && prefetch) prefetch->drain_and_clear();
    static constexpr std::string_view kBatchTrimNotice =
        "\n[batch trimmed to fit context window; inspect fewer files per batch or use "
        "search_files / read_file offset+limit]";
    auto trim_to_budget = [&](std::string& text, size_t cap) {
        if (text.size() <= cap) return;
        if (cap > kBatchTrimNotice.size() + 160) {
            text = clip_middle(text, cap - kBatchTrimNotice.size()) + std::string(kBatchTrimNotice);
        } else if (cap > kBatchTrimNotice.size() + 16) {
            text = clip(text, cap - kBatchTrimNotice.size() - 12) + std::string(kBatchTrimNotice);
        } else {
            text = std::string(kBatchTrimNotice.substr(1));
        }
    };
    const size_t context_limit = static_cast<size_t>(used.context_limit);
    const size_t step_read_cap = std::min<size_t>(
        output_limit * 2, std::max<size_t>(size_t{8192}, context_limit * 3 / 4));
    size_t total_step_reads = 0;
    if (!batch) {
        for (const auto& c : calls) {
            if (is_parallel_read_only_tool(c.value("name", ""))) ++total_step_reads;
        }
    }
    size_t remaining_step_read_budget = step_read_cap;
    size_t remaining_step_reads = total_step_reads;

    auto commit_result = [&](const Json& item, Result& result, int64_t elapsed_ms,
                             const std::string& target, SessionScreen* view, bool is_wave_batch,
                             const std::string* first_batch_content,
                             bool already_finalized = false) {
        if (!already_finalized)
            result.content = finalize_tool_content(cfg_, std::move(result.content));
        result.details.update({{"call_id", item.at("id")},
                               {"name", item.at("name")},
                               {"status", result.status},
                               {"content", result.content},
                               {"duration_ms", elapsed_ms},
                               {"changed", result.changed}});
        log_->append("tool_result", result.details, nullptr, &used);
        remember_inline_reply(result.details);
        track(item.at("name"), item.at("arguments"), result.status, item.at("id"), result.details);
        if (view) {
            view->finish_tool(item.at("name"), target, result.details);
            return;
        }
        if (result.status == "ok" || unit_.active()) return;
        if (first_batch_content && result.content == *first_batch_content) return;
        // The terminal already rendered each member and the totals. Keep machine
        // reports in the journal and provider reply, but still show validation errors.
        if (!opt_.headless && (is_wave_batch || item.value("name", "") == "spawn_unit") &&
            Json::parse(result.content, nullptr, false).contains("reports"))
            return;
        std::cerr << "    " << result.status << "  "
                  << printable(clip(result.content, 600)) << "\n";
    };

    for (size_t i = 0; i < calls.size();) {
        check();
        if (!unit_.active() && consume_steering(true)) {
            if (prefetch) prefetch->drain_and_clear();
            skip_remaining_calls_for_steering(calls, i, used, track);
            break;
        }
        size_t parallel_len = 0;
        if (!batch) {
            // Collect the full contiguous read-only run so step-wide budgeting covers N > 8
            // reads fairly, while still capping concurrent threads to kMaxParallelReadCalls.
            while (i + parallel_len < calls.size() &&
                   is_parallel_read_only_call(calls.at(i + parallel_len), schemas)) {
                ++parallel_len;
            }
        }
        auto* view = SessionScreen::current();
        if (parallel_len >= 2) {
            std::vector<std::string> targets(parallel_len);
            for (size_t k = 0; k < parallel_len; ++k)
                targets[k] = extract_tool_target(cfg_, calls.at(i + k).at("arguments"),
                                                 unit_.active(), false);
            const auto first_name = calls.at(i).value("name", "");
            const auto& first_args = calls.at(i).at("arguments");
            meta_["tool"] = first_name;
            if (unit_.active())
                meta_["tool_path"] = first_args.contains("path") && first_args.at("path").is_string()
                                         ? first_args.at("path").get<std::string>()
                                         : "";
            transition(CorpsState::ToolRunning);
            if (!unit_.active()) {
                if (view) {
                    std::string batch_target =
                        targets[0].empty()
                            ? (std::to_string(parallel_len) + " 项")
                            : (targets[0] + " (+" + std::to_string(parallel_len - 1) + ")");
                    view->start_tool(first_name, batch_target);
                } else {
                    for (size_t k = 0; k < parallel_len; ++k) {
                        const auto item_name = calls.at(i + k).value("name", "");
                        std::cerr << "  → " << printable(item_name)
                                  << (targets[k].empty() ? "" : " " + one_line(dump(targets[k])))
                                  << "\n";
                    }
                }
            }
            std::vector<std::optional<Result>> pre_denied(parallel_len);
            for (size_t k = 0; k < parallel_len; ++k) {
                const auto& item = calls.at(i + k);
                auto gate = authorize(item.at("name").get<std::string>(), item.at("arguments"));
                if (!gate.value("allowed", false)) {
                    pre_denied[k] = Result{"Permission rejected: " + gate.value("reason", "") +
                                               " " + gate.value("note", ""),
                                           "denied"};
                }
            }
            check();
            std::vector<ParallelToolExecResult> outcomes(parallel_len);
            for (size_t chunk_start = 0; chunk_start < parallel_len;
                 chunk_start += kMaxParallelReadCalls) {
                const size_t chunk_end = std::min(parallel_len, chunk_start + kMaxParallelReadCalls);
                const size_t chunk_len = chunk_end - chunk_start;
                std::vector<std::future<ParallelToolExecResult>> futures(chunk_len);
                std::vector<bool> ready(chunk_len, false);
                for (size_t k = chunk_start; k < chunk_end; ++k) {
                    const size_t slot = k - chunk_start;
                    const auto call_id = calls.at(i + k).at("id").get<std::string>();
                    auto item_name = calls.at(i + k).at("name").get<std::string>();
                    auto item_args = calls.at(i + k).at("arguments");
                    if (pre_denied[k]) {
                        if (prefetch) {
                            if (auto dropped = prefetch->take(call_id, item_name, item_args);
                                dropped && dropped->valid()) {
                                try {
                                    (void)dropped->get();
                                } catch (...) {
                                }
                            }
                        }
                        outcomes[k].result = std::move(*pre_denied[k]);
                        ready[slot] = true;
                        continue;
                    }
                    if (prefetch) {
                        if (auto pre = prefetch->take(call_id, item_name, item_args);
                            pre && pre->valid()) {
                            futures[slot] = std::move(*pre);
                            continue;
                        }
                    }
                    try {
                        futures[slot] = std::async(
                            std::launch::async,
                            [this, item_name = std::move(item_name),
                             item_args = std::move(item_args)]() mutable {
                                return run_parallel_read_only(item_name, item_args);
                            });
                    } catch (const std::system_error&) {
                        outcomes[k] = run_parallel_read_only(item_name, item_args);
                        ready[slot] = true;
                    }
                }
                for (size_t k = chunk_start; k < chunk_end; ++k) {
                    const size_t slot = k - chunk_start;
                    if (!ready[slot] && futures[slot].valid()) outcomes[k] = futures[slot].get();
                }
                for (size_t k = chunk_start; k < chunk_end; ++k) {
                    if (outcomes[k].cancelled) throw Cancelled(outcomes[k].cancel_reason);
                }
                check();
            }
            // Enforce a context-aware combined read budget across the full read run and step so
            // wide batches (including N > kMaxParallelReadCalls) cannot blow past context_limit.
            size_t total_batch_bytes = 0;
            for (size_t k = 0; k < parallel_len; ++k) {
                outcomes[k].result.content =
                    finalize_tool_content(cfg_, std::move(outcomes[k].result.content));
                total_batch_bytes += outcomes[k].result.content.size();
            }
            const size_t run_cap =
                remaining_step_reads <= parallel_len
                    ? remaining_step_read_budget
                    : (remaining_step_read_budget * parallel_len) / remaining_step_reads;
            if (total_batch_bytes > run_cap) {
                size_t remaining_budget = run_cap;
                size_t remaining_items = parallel_len;
                std::vector<bool> fixed(parallel_len, false);
                for (;;) {
                    bool progressed = false;
                    const size_t share = remaining_items ? (remaining_budget / remaining_items) : 0;
                    for (size_t k = 0; k < parallel_len; ++k) {
                        if (!fixed[k] && outcomes[k].result.content.size() <= share) {
                            fixed[k] = true;
                            const size_t sz = outcomes[k].result.content.size();
                            remaining_budget = remaining_budget > sz ? remaining_budget - sz : 0;
                            --remaining_items;
                            progressed = true;
                        }
                    }
                    if (!progressed) break;
                }
                const size_t per_item_cap =
                    remaining_items ? (remaining_budget / remaining_items) : (run_cap / parallel_len);
                for (size_t k = 0; k < parallel_len; ++k) {
                    if (fixed[k]) continue;
                    trim_to_budget(outcomes[k].result.content, per_item_cap);
                }
            }
            size_t committed_bytes = 0;
            for (size_t k = 0; k < parallel_len; ++k) {
                committed_bytes += outcomes[k].result.content.size();
                if (unit_.active() && k > 0) {
                    const auto& item = calls.at(i + k);
                    const auto& item_args = item.at("arguments");
                    meta_["tool"] = item.value("name", "");
                    meta_["tool_path"] =
                        item_args.contains("path") && item_args.at("path").is_string()
                            ? item_args.at("path").get<std::string>()
                            : "";
                    transition(CorpsState::ToolRunning);
                }
                files_.commit_read(std::move(outcomes[k].read_commit));
                commit_result(calls.at(i + k), outcomes[k].result, outcomes[k].duration_ms,
                              targets[k], view, false, nullptr, /*already_finalized=*/true);
            }
            remaining_step_read_budget = remaining_step_read_budget > committed_bytes
                                             ? remaining_step_read_budget - committed_bytes
                                             : 0;
            remaining_step_reads =
                remaining_step_reads > parallel_len ? remaining_step_reads - parallel_len : 0;
            i += parallel_len;
            check();
            continue;
        }
        const auto& call = calls.at(i);
        auto name = batch ? "spawn_unit" : call.value("name", "");
        const auto& args = call.at("arguments");
        std::optional<std::future<ParallelToolExecResult>> prefetched;
        if (!batch && prefetch && parallel_len == 1) {
            prefetched = prefetch->take(call.at("id").get<std::string>(), name, args);
        } else if (prefetch) {
            // Barrier before any mutating/non-read-only call: never consume a pre-mutation
            // read prefetch after this call executes.
            prefetch->drain_and_clear();
        }
        meta_["tool"] = name;
        if (unit_.active())
            meta_["tool_path"] = args.contains("path") && args.at("path").is_string()
                                     ? args.at("path").get<std::string>()
                                     : "";
        transition(CorpsState::ToolRunning);
        auto target = extract_tool_target(cfg_, args, unit_.active(), batch);
        if (!unit_.active()) {
            if (view)
                view->start_tool(name, target);
            else
                std::cerr << "  → " << printable(name)
                          << (target.empty() ? "" : " " + one_line(dump(target))) << "\n";
        }
        auto start = Clock::now();
        std::vector<Result> results;
        std::optional<int64_t> prefetched_ms;
        if (prefetched && prefetched->valid()) {
            auto gate = authorize(name, args);
            if (!gate.value("allowed", false)) {
                try {
                    (void)prefetched->get();
                } catch (...) {
                }
                results.push_back(Result{"Permission rejected: " + gate.value("reason", "") + " " +
                                             gate.value("note", ""),
                                         "denied"});
                prefetched_ms = 0;
            } else {
                check();
                auto outcome = prefetched->get();
                if (outcome.cancelled) throw Cancelled(outcome.cancel_reason);
                files_.commit_read(std::move(outcome.read_commit));
                prefetched_ms = outcome.duration_ms;
                results.push_back(std::move(outcome.result));
            }
        } else if (batch) {
            results = dispatch_wave(tools_, calls, schemas, cfg_.slots);
        } else {
            results.push_back(tools_.dispatch(call, schemas));
        }
        auto elapsed = prefetched_ms.value_or(
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
        for (size_t idx = 0; idx < results.size(); ++idx) {
            const auto& item = calls.at(i++);
            const std::string* first_content =
                (batch && idx > 0) ? &results.front().content : nullptr;
            bool finalized = false;
            if (!batch && total_step_reads >= 2 &&
                is_parallel_read_only_tool(item.value("name", ""))) {
                results[idx].content =
                    finalize_tool_content(cfg_, std::move(results[idx].content));
                finalized = true;
                const size_t item_cap =
                    remaining_step_reads <= 1 ? remaining_step_read_budget
                                              : (remaining_step_read_budget / remaining_step_reads);
                trim_to_budget(results[idx].content, item_cap);
                const size_t used_bytes = results[idx].content.size();
                remaining_step_read_budget = remaining_step_read_budget > used_bytes
                                                 ? remaining_step_read_budget - used_bytes
                                                 : 0;
                if (remaining_step_reads > 0) --remaining_step_reads;
            }
            commit_result(item, results[idx], elapsed, target, view, batch, first_content,
                          finalized);
        }
        // Commit every result of the completed wave before delivering cancellation.
        check();
    }
}

} // namespace kilncode
