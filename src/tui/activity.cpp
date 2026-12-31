#include "tui/screen.hpp"
#include "tui/app_ui.hpp"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <sstream>

namespace kilncode {
namespace {
bool settled(const Json& row) {
    const auto& state = row.at("status");
    return state == "done" || state == "error" || state == "not_started" ||
           state == "interrupted" || state == "missing";
}

std::vector<std::string> non_empty_lines(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream input(text);
    for (std::string part; std::getline(input, part);) {
        auto cleaned = printable(part);
        if (!trim(cleaned).empty()) out.push_back(std::move(cleaned));
    }
    return out;
}
} // namespace

void SessionScreen::begin_turn() {
    turn_start_ = Clock::now();
    events_.clear();
    action_.clear();
    tool_preview_.clear();
    last_timing_.reset();
    reasoning_summary_.clear();
    reasoning_tokens_ = 0;
    pulse_dirty_ = false;
    md_.reset();
    tool_composer_ = {};
    read_count_ = search_count_ = detail_top_ = 0;
    explore_seen_.clear();
    dock_focus_ = -1;
}

void SessionScreen::end_turn() {
    turn_start_ = {};
    action_.clear();
    tool_preview_.clear();
    tool_composer_ = {};
    reasoning_tokens_ = 0;
    pulse_dirty_ = false;
    dirty_ = true;
}

int64_t SessionScreen::elapsed_ms() const {
    return turn_start_ == Clock::time_point{} ? -1 :
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - turn_start_).count();
}

std::string SessionScreen::phase() const {
    if (meta_.value("status", "") == "auditing") return "正在审核";
    if (!meta_.at("last_units").empty()) return "主力核对";
    if (!events_.empty()) return "主力思考";
    return "正在思考";
}

void SessionScreen::record_thinking(int64_t ms) {
    reasoning_tokens_ = 0;
    if (ms <= 0) return;
    flush_partial_line();
    std::string dur = ms >= 1000 ? format_elapsed(ms) : "<1s";
    if (events_.size() == 64) events_.pop_front();
    events_.push_back("· 思考 " + dur);
    read_count_ = search_count_ = 0;
    explore_seen_.clear();
    std::cerr << "  · 思考 " << dur << " (ctrl+o 展开)\n";
    dirty_ = true;
    pulse_dirty_ = true;
}

SessionScreen::ProgressPanel SessionScreen::progress(const TerminalSize& size) const {
    ProgressPanel prog;
    const auto elapsed = elapsed_ms();
    if (elapsed < 0) {
        prog.rows = {"  ·  正在处理…"};
        return prog;
    }
    const auto snap = telemetry();
    prog.rows.push_back(pulse_line(size.cols, snap, false));
    const bool has_draft = tool_composer_.has_draft;
    const int draft_reserve = (has_draft && size.rows >= 4) ? 1 : 0;
    int dock_budget = std::clamp(size.rows - 3 - draft_reserve, 0, 6);
    if (dock_budget >= 2) {
        for (auto& r : dock_rows(size.cols, dock_budget, snap)) prog.rows.push_back(std::move(r));
    }
    if (!tool_composer_.pending.empty()) {
        int pending_budget = std::max(0, size.rows - int(prog.rows.size()) - draft_reserve - 2);
        if (pending_budget >= 1) {
            append_pending_preview_rows(prog.rows, tool_composer_.pending,
                                        tool_composer_.queue_paused, size.cols, pending_budget);
        }
    }
    if (has_draft && int(prog.rows.size()) + 1 < size.rows) {
        const std::string lead = "  › ";
        const int indent = cells(lead);
        const int room = std::max(4, size.cols - indent);
        const int max_lines = (size.rows - int(prog.rows.size()) >= 3) ? 2 : 1;
        std::vector<std::string> wrapped_draft;
        std::string flat = printable(tool_composer_.draft);
        size_t pos = 0;
        while (pos <= flat.size()) {
            auto nl = flat.find('\n', pos);
            auto seg = std::string_view(flat).substr(
                pos, nl == std::string::npos ? flat.size() - pos : nl - pos);
            if (seg.empty()) {
                wrapped_draft.emplace_back();
            } else {
                while (!seg.empty()) {
                    auto n = fit(seg, room);
                    if (!n) break;
                    wrapped_draft.emplace_back(seg.substr(0, n));
                    seg.remove_prefix(n);
                }
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        if (wrapped_draft.empty()) wrapped_draft.emplace_back();
        const int total_lines = int(wrapped_draft.size());
        const int start_line = std::max(0, total_lines - max_lines);
        prog.offset = int(prog.rows.size());
        for (int i = start_line; i < total_lines; ++i) {
            std::string prefix = (i == start_line) ? lead : std::string(size_t(indent), ' ');
            if (i == start_line && start_line > 0) prefix = "  … ";
            prog.rows.push_back(prefix + wrapped_draft[size_t(i)]);
        }
        prog.band = int(prog.rows.size()) - prog.offset;
        prog.row = int(prog.rows.size()) - 1;
        prog.col = std::min(size.cols, cells(prog.rows.back()));
    }
    prog.rows.push_back(mode_strip(size.cols, snap, has_draft, has_draft));
    if (!has_draft) {
        prog.row = int(prog.rows.size()) - 1;
        prog.col = 0;
    }
    return prog;
}

void SessionScreen::start_tool(const std::string& name, const std::string& target) {
    flush_partial_line();
    reasoning_tokens_ = 0;
    action_ = one_line(name) + (target.empty() ? "" : "  " + one_line(target, 512));
    tool_preview_.clear();
    dirty_ = true;
    pulse_dirty_ = true;
    if (name == "shell" || name == "exec_command" || name == "edit_file" ||
        name == "apply_patch" || name == "read_file" || name == "search_files")
        refresh(true);
}

void SessionScreen::finish_tool(const std::string& name, const std::string& target, const Json& result) {
    flush_partial_line();
    const auto duration = result.at("duration_ms").get<int64_t>();
    const auto& status = result.at("status");
    const bool ok = status == "ok";
    const bool skipped = status == "skipped_by_steering";
    const auto& body = result.at("content").get_ref<const std::string&>();
    auto info = one_line(name) + (target.empty() ? "" : "  " + one_line(target, 1024));
    if (ok && name == "apply_patch" && target.empty() && result.contains("files") &&
        result.at("files").is_array() && !result.at("files").empty()) {
        const auto& files = result.at("files");
        int total_add = 0, total_rem = 0;
        for (const auto& f : files) {
            if (!f.is_object()) continue;
            total_add += f.value("added", 0);
            total_rem += f.value("removed", 0);
        }
        std::string counts = " (+" + std::to_string(total_add) + " -" + std::to_string(total_rem) + ")";
        if (files.size() == 1 && files[0].is_object()) {
            info = "apply_patch  " + one_line(files[0].value("path", ""), 512) + counts;
        } else {
            info = "apply_patch  " + std::to_string(files.size()) + " files" + counts;
        }
    }
    if (skipped) {
        if (events_.size() == 64) events_.pop_front();
        events_.push_back("↷ " + info + "  ·  已跳过（新引导）");
        action_.clear();
        tool_preview_.clear();
        read_count_ = search_count_ = 0;
        explore_seen_.clear();
        const int cols = TerminalSize{}.cols;
        const std::string note = "  已跳过（新引导）";
        std::cerr << "  ↷ " << line(info, std::max(18, cols - cells(note) - 4)) << note << "\n";
        dirty_ = true;
        return;
    }
    auto timing = "  ·  " + std::to_string(duration) + " ms";
    auto outcome = ok ? "✓ " : status == "denied" ? "◇ 拒绝 " : "× ";
    std::string output;
    if (name == "shell" || name == "exec_command" || !ok) {
        auto first = body.find('\n');
        auto head = body.substr(0, first);
        bool code = name == "shell" && (head.starts_with("exit ") || head.starts_with("signal "));
        if (code) {
            timing += "  ·  " + (head.starts_with("exit ") ? "退出码 " + head.substr(5) : head);
        }
        output = printable(clip(code ? std::string_view(body).substr(first == body.npos ? body.size() : first + 1)
                                     : std::string_view(body), 4096));
    }
    std::string diff_detail;
    if (ok && (name == "edit_file" || name == "apply_patch")) {
        diff_detail = extract_plain_diff_detail(result);
    }
    const bool wave = name == "spawn_unit" && !meta_.at("last_units").empty() &&
                      (ok || Json::parse(body, nullptr, false).contains("reports"));
    if (events_.size() == 64) events_.pop_front();
    const std::string& detail_body = !output.empty() ? output : diff_detail;
    events_.push_back(outcome + info + timing + (detail_body.empty() || wave ? "" : "\n" + detail_body));
    action_.clear();
    tool_preview_.clear();
    const bool is_explore = (name == "read_file" || name == "search_files");
    if (is_explore && ok) {
        // Fold adjacent read_file / search_files calls into one Codex-style Exploring row.
        if ((read_count_ + search_count_) > 0 && !history_.empty() && !history_.back().styled &&
            history_.back().text == read_line_ && partial_.empty()) {
            bytes_ -= history_.back().text.size();
            history_.pop_back();
            pending_ = 0;
        } else {
            read_count_ = search_count_ = 0;
            read_ms_ = 0;
            read_names_.clear();
            explore_seen_.clear();
        }
        if (name == "read_file") ++read_count_;
        else ++search_count_;
        read_ms_ += duration;
        std::string label = name == "search_files"
                                ? ("搜 " + line(target.empty() ? "." : target, 24))
                                : line(target.empty() ? "." : target, 28);
        if (std::find(explore_seen_.begin(), explore_seen_.end(), label) == explore_seen_.end()) {
            explore_seen_.push_back(label);
            if (explore_seen_.size() <= 3)
                read_names_ += (explore_seen_.size() == 1 ? "" : "、") + label;
        }
        std::string counts;
        if (read_count_ > 0 && search_count_ > 0) {
            counts = "已读 " + std::to_string(read_count_) + " 项 · 已搜 " +
                     std::to_string(search_count_) + " 项";
        } else if (read_count_ > 0) {
            counts = "已读 " + std::to_string(read_count_) + " 项";
        } else {
            counts = "已搜 " + std::to_string(search_count_) + " 项";
        }
        const int total_explore = read_count_ + search_count_;
        read_line_ = "  • 已探索 · " + counts + "  ·  " + read_names_ +
                     (total_explore > 3 || explore_seen_.size() > 3 ? " 等" : "") + "  ·  " +
                     std::to_string(read_ms_) + " ms";
        std::cerr << read_line_ << "\n";
    } else {
        read_count_ = search_count_ = 0;
        explore_seen_.clear();
        if (!wave) {
            const int cols = TerminalSize{}.cols;
            std::cerr << "  " << outcome << line(info, std::max(18, cols - cells(timing) - 4))
                      << timing << "\n";
            if (ok && (name == "edit_file" || name == "apply_patch")) {
                flush_partial_line();
                for (auto& dl : format_diff_preview(result, cols, color_, light_, 10))
                    push_history(std::move(dl));
            } else if (!output.empty()) {
                auto preview_lines = non_empty_lines(output);
                const size_t shown = std::min<size_t>(preview_lines.size(), 3);
                for (size_t i = 0; i < shown; ++i) {
                    std::cerr << (i == 0 ? "    └ " : "      ")
                              << line(preview_lines[i], std::max(16, cols - 6)) << "\n";
                }
                if (preview_lines.size() > shown) {
                    std::cerr << "      … +" << (preview_lines.size() - shown)
                              << " 行 (ctrl+o 展开)\n";
                }
            }
        }
    }
    dirty_ = true;
}

std::vector<std::string> SessionScreen::detail_rows(int cols) const {
    std::vector<std::string> rows;
    std::vector<std::string> expanded;
    auto preview = [](std::string s) {
        if (s.ends_with("[truncated]")) {
            s.resize(s.size() - 11);
            s = trim(s) + "…";
        }
        return s;
    };
    auto add = [&](const std::string& text) {
        std::istringstream input(printable(text));
        for (std::string part; std::getline(input, part);) {
            std::string_view rest(part);
            do {
                auto n = fit(rest, cols);
                if (!n && !rest.empty()) break;
                rows.emplace_back(rest.substr(0, n));
                rest.remove_prefix(n);
            } while (!rest.empty());
        }
    };
    // Keep the roster together. Show text that didn't fit below the timeline.
    auto brief = [&](const Json& unit, const std::string& label, const std::string& key) {
        auto text = preview(unit.value(key, ""));
        auto summary = line(text, cols - 8);
        add("  " + label + "  " + summary);
        if (summary != text)
            expanded.push_back("第 " + std::to_string(unit.value("wave_index", 0)) + " 波  ·  " +
                               unit.value("name", "") + "  ·  " + label + "\n" + text);
    };
    add("主力  ·  " + line(meta_.value("task", ""), cols - 10));
    if (last_timing_.has_value()) {
        const auto& t = *last_timing_;
        std::string parts;
        auto append_metric = [&](const char* label, int64_t ms) {
            if (ms < 0) return;
            if (!parts.empty()) parts += " · ";
            parts += label;
            parts += " ";
            parts += std::to_string(ms);
            parts += "ms";
        };
        append_metric("首字", t.first_visible_text_ms);
        if (t.thinking_ms > 0) append_metric("思考", t.thinking_ms);
        append_metric("首工具参数", t.first_tool_arg_ms);
        append_metric("流式总计", t.response_done_ms);
        if (!parts.empty()) add("耗时  " + parts);
    }
    if (!reasoning_summary_.empty()) add("摘要  " + reasoning_summary_);
    for (const auto* key : {"last_units", "active_units"}) {
        const auto& units = meta_.at(key);
        for (const auto& u : units) {
            std::string head = "第 " + std::to_string(u.value("wave_index", 0)) + " 波  ·  " +
                               unit_phase(u) + "  " + u.value("name", "") + "  ·  " + unit_route(u);
            int64_t tok = u.value("output_tokens", int64_t{0});
            if (tok <= 0) tok = u.value("context_tokens", int64_t{0});
            if (tok > 0) head += "  ·  ↓ " + format_tokens(tok) + " tokens";
            double rate = u.value("tok_s", -1.0);
            if (rate >= 0.5) head += "  ·  ~" + std::to_string(std::llround(rate)) + " tok/s";
            int cpct = u.value("cache_pct", -1);
            if (cpct >= 0) head += "  ·  缓存 " + std::to_string(cpct) + "%";
            add(head);
            brief(u, "任务", "task");
            for (const auto& path : u.value("files", Json::array())) add("  范围  " + path.get<std::string>());
            if (u.contains("recent_tools")) {
                for (const auto& t : u.at("recent_tools")) {
                    auto status = t.value("status", "");
                    auto label = status == "ok" ? "成功" : status == "running" ? "运行中" :
                                 status == "error" ? "失败" : status == "denied" ? "已拒绝" :
                                 status == "skipped_by_steering" ? "已跳过" :
                                 status == "interrupted" ? "已中断" : status;
                    add("  ↳ " + t.value("name", "") + "  " + t.value("path", "") + "  ·  " +
                        label + (t.contains("duration_ms")
                            ? "  ·  " + std::to_string(t.value("duration_ms", 0LL)) + " ms" : ""));
                }
            }
            if (settled(u)) brief(u, "结果", "summary");
        }
    }
    if (!events_.empty()) add("主力工具  ·  最近 " + std::to_string(events_.size()) + " 项");
    for (const auto& event : events_) add(preview(event));
    if (!action_.empty()) add("› 正在执行  " + action_);
    else if (events_.empty() && meta_.at("last_units").empty() && meta_.at("active_units").empty())
        add("暂无工具记录");
    for (const auto& text : expanded) add(text);
    return rows;
}
} // namespace kilncode
