#include "tui/screen.hpp"
#include "tui/app_ui.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace kilncode {
namespace {
std::string latest_reasoning_headline(std::string_view summary) {
    auto trim_sv = [](std::string_view s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
        return s;
    };
    auto clean_headline = [&](std::string_view s) -> std::string {
        s = trim_sv(s);
        while (!s.empty() && (s.front() == '#' || s.front() == '-' || s.front() == '*')) {
            if (s.starts_with("**")) break;
            s.remove_prefix(1);
            s = trim_sv(s);
        }
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (i + 1 < s.size() && ((s[i] == '*' && s[i + 1] == '*') ||
                                     (s[i] == '_' && s[i + 1] == '_'))) {
                ++i;
                continue;
            }
            out += s[i];
        }
        return trim(one_line(out, 160));
    };
    summary = trim_sv(summary);
    if (summary.empty()) return {};
    size_t sec = summary.rfind("\n\n");
    std::string_view tail = (sec == std::string_view::npos) ? summary : summary.substr(sec + 2);
    size_t pos = 0;
    while (pos < tail.size()) {
        auto nl = tail.find('\n', pos);
        auto seg = tail.substr(pos, nl == std::string_view::npos ? tail.size() - pos : nl - pos);
        auto cleaned = clean_headline(seg);
        if (!cleaned.empty()) return cleaned;
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return {};
}

bool unit_is_settled(const Json& row) {
    const auto& state = row.at("status");
    return state == "done" || state == "error" || state == "not_started" ||
           state == "interrupted" || state == "missing";
}

std::string short_path(const std::string& p) {
    if (p.empty()) return {};
    auto slash = p.rfind('/');
    return slash == p.npos ? p : p.substr(slash + 1);
}

std::string unit_live_activity(const Json& row) {
    if (unit_is_settled(row)) {
        if (row.value("status", "") == "error") {
            auto summary = trim(row.value("summary", ""));
            if (!summary.empty()) return "失败 · " + one_line(summary, 60);
        }
        return {};
    }
    const auto phase = row.value("phase", "");
    const int retry_sec = row.value("retry_sec", 0);
    if (phase == "retrying") {
        return retry_sec > 0 ? ("限流重试 " + std::to_string(retry_sec) + "s") : "限流重试中";
    }
    const auto tool = row.value("tool", "");
    if (!tool.empty()) {
        std::string label = tool == "read_file" ? "读取" : tool == "search_files" ? "搜索" :
                            tool == "edit_file" ? "编辑" : tool == "apply_patch" ? "补丁" :
                            (tool == "shell" || tool == "exec_command") ? "命令" : tool;
        auto path = short_path(row.value("path", ""));
        return path.empty() ? label : (label + " " + path);
    }
    if (phase == "responding") return "整理回复";
    if (phase == "thinking" || row.value("status", "") == "thinking") return "思考中";
    if (phase == "connecting") return "连接中";
    return {};
}

std::string worker_dock_line(const Json& row, int cols, bool focused) {
    const auto name = line(row.value("name", ""), std::clamp(cols / 5, 6, 16));
    std::string left = std::string(focused ? "› " : "  ") + unit_phase(row) + "  " + name;

    std::string right;
    if (row.contains("started_ms") && row.at("started_ms").is_number_integer()) {
        int64_t end_ms = row.value("finished_ms", now_ms());
        right = SessionScreen::format_elapsed(end_ms - row.at("started_ms").get<int64_t>());
    }
    int64_t out_tok = row.value("output_tokens", int64_t{0});
    int64_t ctx_tok = row.value("context_tokens", int64_t{0});
    int64_t shown_tok = out_tok > 0 ? out_tok : ctx_tok;
    if (shown_tok > 0) {
        if (!right.empty()) right += " · ";
        right += "↓ " + SessionScreen::format_tokens(shown_tok) + " tokens";
    }
    const double rate = row.value("tok_s", -1.0);
    if (!unit_is_settled(row) && rate >= 0.5 && cols >= 78) {
        if (!right.empty()) right += " · ";
        right += "~" + std::to_string(std::llround(rate)) + " tok/s";
    }

    // Preserve human-readable mission description (task) instead of hiding it behind a file path.
    std::string mission = one_line(row.value("task", ""), 160);
    if (mission.empty() && row.contains("files") && row.at("files").is_array() && !row.at("files").empty())
        mission = one_line(row.at("files").front().get<std::string>(), 80);
    auto activity = unit_live_activity(row);
    if (!activity.empty()) mission = mission.empty() ? activity : (mission + " · " + activity);

    const int name_col = std::min(30, std::max(16, cols / 3));
    if (cells(left) < name_col) left += std::string(name_col - cells(left), ' ');
    else left += "  ";

    const int right_cells = cells(right);
    const int avail = cols - cells(left) - (right_cells ? right_cells + 2 : 0);
    if (avail >= 4 && !mission.empty()) left += line(mission, avail);
    if (right_cells && cols >= cells(left) + right_cells + 1) {
        left += std::string(cols - cells(left) - right_cells, ' ') + right;
    }
    return line(left, cols);
}
} // namespace

std::string SessionScreen::format_tokens(int64_t count) {
    if (count < 0) count = 0;
    if (count < 1000) return std::to_string(count);
    std::ostringstream os;
    os << std::fixed << std::setprecision(1);
    if (count < 1000000) os << (double(count) / 1000.0) << "k";
    else os << (double(count) / 1000000.0) << "M";
    return os.str();
}

std::string SessionScreen::format_elapsed(int64_t ms) {
    auto s = std::max<int64_t>(0, ms / 1000);
    return (s >= 60 ? std::to_string(s / 60) + "m " : "") + std::to_string(s % 60) + "s";
}

TelemetrySnapshot SessionScreen::telemetry() const {
    if (telemetry_) return telemetry_();
    TelemetrySnapshot snap;
    snap.active = turn_start_ != Clock::time_point{};
    snap.elapsed_ms = std::max<int64_t>(0, elapsed_ms());
    snap.label = phase();
    snap.mode = meta_.value("permission_mode", "full");
    if (meta_.contains("context") && meta_.at("context").is_object()) {
        const auto& ctx = meta_.at("context");
        auto limit = ctx.value("limit", uint64_t{0});
        auto used = ctx.value("used", uint64_t{0});
        if (limit > 0) snap.context_pct = int(std::min<uint64_t>(100, used * 100 / limit));
    }
    return snap;
}

std::string SessionScreen::pulse_line(int cols, const TelemetrySnapshot& snap, bool streaming) const {
    static constexpr const char* dots[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
    int64_t ms = snap.elapsed_ms > 0 ? snap.elapsed_ms : std::max<int64_t>(0, elapsed_ms());
    std::string prefix = color_ ? dots[(ms / 120) % 10] : "+";

    std::string label;
    if (!action_.empty()) {
        const bool exploring =
            action_.starts_with("read_file") || action_.starts_with("search_files");
        label = (exploring ? "正在探索 " : "正在执行 ") + line(action_, std::max(10, cols / 3));
    } else if (snap.active && !snap.label.empty()) {
        label = snap.label;
    } else if (streaming) {
        label = "整理回复";
    } else {
        label = phase();
    }

    std::string metrics = format_elapsed(ms);
    if (snap.output_tokens > 0) metrics += " · ↓ " + format_tokens(snap.output_tokens) + " tokens";
    if (snap.tok_s >= 0.5 && !snap.retrying)
        metrics += " · ~" + std::to_string(std::llround(snap.tok_s)) + " tok/s";
    metrics += " · 缓存 " + (snap.cache_pct >= 0 ? std::to_string(snap.cache_pct) + "%" : "--");
    if (snap.context_pct >= 0) metrics += " · 上下文 " + std::to_string(snap.context_pct) + "%";

    std::string full = prefix + " " + label + "… (" + metrics + ")";
    if (!action_.empty() && !tool_preview_.empty() && cols >= 68) {
        int budget = std::min(std::max(10, cols / 4), cols - cells(full) - 3);
        if (budget >= 10) {
            std::string with_preview =
                prefix + " " + label + " · " + line(tool_preview_, budget) + "… (" + metrics + ")";
            if (cells(with_preview) <= cols) return with_preview;
        }
    } else if (action_.empty() && snap.active && snap.phase == StreamPhase::Thinking) {
        std::string tok_tag = reasoning_tokens_ > 0
                                  ? ("~" + format_tokens(reasoning_tokens_) + " tok")
                                  : std::string{};
        std::string headline = latest_reasoning_headline(reasoning_summary_);
        if (!headline.empty() && cols >= 60) {
            std::string suffix = tok_tag.empty() ? std::string{} : (" · " + tok_tag);
            int budget = std::min(std::max(12, cols / 3),
                                  cols - cells(full) - cells(suffix) - 3);
            if (budget >= 8) {
                std::string with_head = prefix + " " + label + " · " +
                                        line(headline, budget) + suffix + "… (" + metrics + ")";
                if (cells(with_head) <= cols) return with_head;
            }
            int head_budget = std::min(std::max(12, cols / 3), cols - cells(full) - 3);
            if (head_budget >= 8) {
                std::string with_head = prefix + " " + label + " · " +
                                        line(headline, head_budget) + "… (" + metrics + ")";
                if (cells(with_head) <= cols) return with_head;
            }
        }
        if (!tok_tag.empty()) {
            std::string with_tok =
                prefix + " " + label + " · " + tok_tag + "… (" + metrics + ")";
            if (cells(with_tok) <= cols) return with_tok;
        }
    }
    if (cells(full) <= cols) return full;

    // Narrow fallback: prioritize label, elapsed/retry, cache, and token readout.
    std::string compact = format_elapsed(ms);
    if (snap.output_tokens > 0) compact += " · ↓" + format_tokens(snap.output_tokens);
    else if (action_.empty() && snap.active && snap.phase == StreamPhase::Thinking &&
             reasoning_tokens_ > 0)
        compact += " · ~" + format_tokens(reasoning_tokens_) + " tok";
    if (snap.cache_pct >= 0) compact += " · 缓存 " + std::to_string(snap.cache_pct) + "%";
    else if (snap.context_pct >= 0) compact += " · 上下文 " + std::to_string(snap.context_pct) + "%";
    std::string mid = prefix + " " + label + "… (" + compact + ")";
    return line(mid, cols);
}

std::string SessionScreen::mode_strip(int cols, const TelemetrySnapshot& snap, bool running,
                                      bool draft) const {
    std::string mode = snap.mode.empty() ? meta_.value("permission_mode", "full") : snap.mode;
    const bool has_dock = dock_count() > 0;
    std::string lead = "▸▸ " + mode + (running ? " (Shift+Tab)" : "");
    std::string core;
    if (running) {
        core = draft ? "Enter 纠偏 · Tab 排队 · Esc 中止" : "Esc 中止 · Ctrl+C 任务菜单";
    } else {
        core = "Esc 中止";
    }
    std::string extras = " · Ctrl+O 详情";
    if (has_dock) extras += " · ↓ 管理";

    std::string full = lead + " · " + core + extras;
    if (cells(full) <= cols) return full;
    std::string no_lead = core + extras;
    if (cells(no_lead) <= cols) return no_lead;
    if (cells(core) <= cols) return core;
    return line(core, cols);
}

int SessionScreen::dock_count() const {
    if (meta_.contains("active_units") && meta_.at("active_units").is_array() &&
        !meta_.at("active_units").empty())
        return int(meta_.at("active_units").size());
    if (meta_.contains("last_units") && meta_.at("last_units").is_array())
        return int(meta_.at("last_units").size());
    return 0;
}

void SessionScreen::set_dock_focus(int idx) {
    int count = dock_count();
    if (count <= 0 || idx < 0) dock_focus_ = -1;
    else dock_focus_ = std::clamp(idx, 0, count - 1);
    dirty_ = true;
}

void SessionScreen::inspect_focused_unit() {
    int count = dock_count();
    if (count <= 0 || dock_focus_ < 0) return;
    if (!details_) toggle_details();
    const auto& units = !meta_.at("active_units").empty() ? meta_.at("active_units") : meta_.at("last_units");
    if (dock_focus_ >= int(units.size())) return;
    const auto target_name = units[size_t(dock_focus_)].value("name", "");
    auto rows = detail_rows(TerminalSize{}.cols);
    for (int i = 0; i < int(rows.size()); ++i) {
        if (rows[i].starts_with("第 ") && rows[i].find("  " + target_name + "  ") != std::string::npos) {
            detail_top_ = i;
            break;
        }
    }
    dirty_ = true;
}

std::vector<std::string> SessionScreen::dock_rows(int cols, int max_rows,
                                                  const TelemetrySnapshot& snap) const {
    if (max_rows < 2 || cols < 20) return {};
    const bool has_active = meta_.contains("active_units") && meta_.at("active_units").is_array() &&
                            !meta_.at("active_units").empty();
    const bool has_last = meta_.contains("last_units") && meta_.at("last_units").is_array() &&
                          !meta_.at("last_units").empty();
    if (!has_active && !has_last) return {};
    const auto& units = has_active ? meta_.at("active_units") : meta_.at("last_units");

    std::vector<std::string> rows;
    // Main agent row (● main) + active wave plan/route summary when a wave is running.
    std::string main_left = "● main";
    std::string main_status = snap.active ? (!snap.label.empty() ? snap.label : phase()) : "待命";
    if (has_active) {
        auto waiting = std::count_if(units.begin(), units.end(),
                                     [](const auto& u) { return !unit_is_settled(u); });
        main_status = (waiting ? ("等待 " + std::to_string(waiting) + " 人") : std::string("汇总结果")) +
                      " · 第 " + std::to_string(meta_.value("wave", 0)) + " 波 · 计划 " +
                      std::to_string(units.size()) + " 项 · " + unit_route(units.front());
    }
    std::string main_right;
    int64_t ms = snap.elapsed_ms > 0 ? snap.elapsed_ms : elapsed_ms();
    if (ms >= 0) main_right = format_elapsed(ms);
    if (snap.output_tokens > 0) {
        if (!main_right.empty()) main_right += " · ";
        main_right += "↓ " + format_tokens(snap.output_tokens) + " tokens";
    }
    main_left += "  ";
    int right_cells = cells(main_right);
    int avail = cols - cells(main_left) - (right_cells ? right_cells + 2 : 0);
    if (has_active && cells(main_status) > avail) {
        // Keep wave plan & executor route intact before appending right-side counters.
        main_left += line(main_status, std::max(avail, cols - cells(main_left)));
        right_cells = 0;
    } else if (avail >= 4) {
        main_left += line(main_status, avail);
    }
    if (right_cells && cols >= cells(main_left) + right_cells + 1)
        main_left += std::string(cols - cells(main_left) - right_cells, ' ') + main_right;
    rows.push_back(line(main_left, cols));

    const int budget = max_rows - 1;
    const int total = int(units.size());
    const bool overflow = total > budget;
    const int shown = overflow ? std::max(1, budget - 1) : total;
    int start = 0;
    if (overflow && dock_focus_ >= shown) start = std::min(total - shown, dock_focus_ - shown + 1);
    for (int i = start; i < std::min(total, start + shown); ++i) {
        rows.push_back(worker_dock_line(units[size_t(i)], cols, i == dock_focus_));
    }
    if (overflow) {
        rows.push_back(line("  + " + std::to_string(total - shown) + " more · ↓ 管理", cols));
    }
    return rows;
}

void append_pending_preview_rows(std::vector<std::string>& rows,
                                 const std::vector<PendingPreviewItem>& items, bool queue_paused,
                                 int cols, int max_rows) {
    if (items.empty() || cols < 8 || max_rows <= 0) return;

    constexpr int kPreviewLineLimit = 3;
    const int body_room = std::max(4, cols - 4);

    auto wrap_item = [&](std::string_view raw) -> std::vector<std::string> {
        std::string clean = printable(raw);
        std::vector<std::string> wrapped;
        bool truncated = false;
        size_t pos = 0;
        while (pos <= clean.size() && !truncated) {
            auto nl = clean.find('\n', pos);
            auto seg = std::string_view(clean).substr(
                pos, nl == std::string::npos ? clean.size() - pos : nl - pos);
            if (!seg.empty() && seg.back() == '\r') seg.remove_suffix(1);
            if (seg.empty()) {
                if (int(wrapped.size()) >= kPreviewLineLimit) {
                    truncated = true;
                    break;
                }
                wrapped.emplace_back();
            } else {
                while (!seg.empty()) {
                    if (int(wrapped.size()) >= kPreviewLineLimit) {
                        truncated = true;
                        break;
                    }
                    auto n = fit(seg, body_room);
                    if (!n) break;
                    wrapped.emplace_back(seg.substr(0, n));
                    seg.remove_prefix(n);
                }
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        std::vector<std::string> out;
        if (wrapped.empty()) wrapped.emplace_back();
        out.reserve(wrapped.size() + (truncated ? 1 : 0));
        for (size_t i = 0; i < wrapped.size(); ++i) {
            out.push_back((i == 0 ? "  ↳ " : "    ") + wrapped[i]);
        }
        if (truncated) out.push_back("    …");
        return out;
    };

    auto push_section_items = [&](const std::vector<std::string_view>& texts, int& budget) {
        if (budget <= 0 || texts.empty()) return;
        std::vector<std::vector<std::string>> rendered;
        rendered.reserve(texts.size());
        for (auto t : texts) rendered.push_back(wrap_item(t));
        // Keep the most recent items visible when many messages are queued.
        size_t start = rendered.size();
        int used = 0;
        while (start > 0) {
            const int need = int(rendered[start - 1].size());
            if (used > 0 && used + need > budget) break;
            used += need;
            --start;
            if (used >= budget) break;
        }
        for (size_t i = start; i < rendered.size() && budget > 0; ++i) {
            for (auto& r : rendered[i]) {
                if (budget <= 0) break;
                rows.push_back(std::move(r));
                --budget;
            }
        }
    };

    int budget = max_rows;
    if (queue_paused) {
        std::string full = "队列已暂停 " + std::to_string(items.size()) +
                           " 条 · 退出会丢弃 · Shift+← 或 Alt+↑ 取回编辑";
        std::string compact =
            "队列已暂停 " + std::to_string(items.size()) + " 条 · 退出会丢弃";
        rows.push_back(cells(full) <= cols ? full : line(compact, cols));
        --budget;
        std::vector<std::string_view> all_texts;
        all_texts.reserve(items.size());
        for (const auto& it : items) all_texts.push_back(it.text);
        push_section_items(all_texts, budget);
        return;
    }

    std::vector<std::string_view> steers, followups;
    for (const auto& it : items) {
        if (it.steer) steers.push_back(it.text);
        else followups.push_back(it.text);
    }

    if (!steers.empty() && budget > 0) {
        std::string full = "⚡ 中途引导 " + std::to_string(steers.size()) +
                           " 条 · 已加入中途引导（即将抢占注入）";
        std::string compact = "⚡ 已加入中途引导 " + std::to_string(steers.size()) + " 条";
        rows.push_back(cells(full) <= cols ? full : line(compact, cols));
        --budget;
        const int reserve_followup = !followups.empty() ? 1 : 0;
        int steer_budget = std::max(0, budget - reserve_followup);
        int before = int(rows.size());
        push_section_items(steers, steer_budget);
        budget -= (int(rows.size()) - before);
    }

    if (!followups.empty() && budget > 0) {
        std::string full = "⏳ 排队消息 · 已排队 " + std::to_string(followups.size()) +
                           " 条 · 当前步骤后注入 · Shift+← 取回";
        std::string compact =
            "已排队 " + std::to_string(followups.size()) + " 条 · 当前步骤后注入";
        rows.push_back(cells(full) <= cols ? full : line(compact, cols));
        --budget;
        push_section_items(followups, budget);
    }
}

} // namespace kilncode
