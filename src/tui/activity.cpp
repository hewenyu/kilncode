#include "tui/screen.hpp"
#include "tui/app_ui.hpp"
#include <algorithm>
#include <iostream>
#include <sstream>

namespace kilncode {
namespace {
std::string seconds(int64_t ms) {
    auto s = std::max<int64_t>(0, ms / 1000);
    return (s >= 60 ? std::to_string(s / 60) + "m " : "") + std::to_string(s % 60) + "s";
}

bool settled(const Json& row) {
    const auto& state = row.at("status");
    return state == "done" || state == "error" || state == "not_started" ||
           state == "interrupted" || state == "missing";
}

std::string member_line(const Json& row, int cols) {
    const auto name = line(row.value("name", ""), std::clamp(cols / 5, 6, 18));
    auto text = unit_phase(row) + "  " + name;
    std::string time;
    if (row.contains("started_ms"))
        time = seconds(row.value("finished_ms", now_ms()) - row.at("started_ms").get<int64_t>());
    std::string action, target;
    if (!row.at("files").empty()) target = row.at("files").front();
    std::string fixed = target.empty() ? line(row.value("task", ""), 28)
                                       : "负责 " + line(target, 28);
    if (row.at("files").size() > 1) fixed += " 等 " + std::to_string(row.at("files").size()) + " 项";
    if (settled(row)) {
        if (!row.at("changes").empty()) {
            action = "已改";
            target = row.at("changes").front();
        } else if (row.at("status") == "error") target = row.value("summary", "");
    } else {
        target.clear();
        auto tool = row.value("tool", "");
        if (!tool.empty()) {
            action = tool == "read_file" ? "读取" : tool == "edit_file" ? "编辑" :
                     tool == "shell" ? "命令" : tool;
            if (tool == "read_file" || tool == "edit_file") target = row.value("path", target);
        } else if (row.at("status") == "thinking") {
            action = "思考";
            if (row.contains("recent_tools")) {
                auto last = row.at("recent_tools").back().value("name", "");
                if (last == "read_file" || last == "edit_file") {
                    action += last == "read_file" ? " · 上次读取" : " · 上次编辑";
                    target = row.value("path", target);
                }
            }
        }
    }
    if (!settled(row)) {
        action = fixed + (action.empty() ? "" : "  ·  " + action);
    } else if (target.empty()) target = row.value("task", "");
    text += std::string(std::max(2, std::min(28, cols / 3) - cells(text)), ' ') + action;
    if (!target.empty()) text += (action.empty() ? "" : " ") + one_line(target, 300);
    if (!time.empty() && cols >= 36) {
        text = line(text, cols - cells(time) - 2);
        text += std::string(std::max(1, cols - cells(text) - cells(time)), ' ') + time;
    }
    return line(text, cols);
}
} // namespace

void SessionScreen::begin_turn() {
    turn_start_ = Clock::now();
    events_.clear();
    action_.clear();
    read_count_ = detail_top_ = 0;
}

void SessionScreen::end_turn() {
    turn_start_ = {};
    action_.clear();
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

std::vector<std::string> SessionScreen::progress(const TerminalSize& size) const {
    const auto& units = meta_.at("active_units");
    std::vector<std::string> rows;
    const auto elapsed = elapsed_ms();
    if (elapsed < 0) return {"  ·  正在处理…"};
    std::string status = "正在执行";
    if (!units.empty()) {
        auto waiting = std::count_if(units.begin(), units.end(), [](const auto& u) { return !settled(u); });
        status = waiting ? "等待 " + std::to_string(waiting) + " 人" : "汇总结果";
        // Keep a member's row stable until the entire wave settles. Reserve space
        // for the transcript even on a short terminal.
        int room = std::max(0, size.rows - 4);
        if (room > int(units.size())) {
            rows.push_back("第 " + std::to_string(meta_.value("wave", 0)) + " 波 · 计划 " +
                           std::to_string(units.size()) + " 项  ·  " + unit_route(units.front()));
            --room;
        }
        const bool compact = int(units.size()) > room;
        for (const auto& unit : units) {
            if (room <= 0) break;
            if (compact && waiting && settled(unit)) continue;
            rows.push_back(member_line(unit, size.cols));
            --room;
        }
    } else if (!action_.empty() && size.rows > 3) {
        rows.push_back("› " + action_);
    } else if (action_.empty()) status = phase();
    auto hint = " · Esc 中止";
    auto text = "◷ " + status + " · " + seconds(elapsed) + hint;
    if (cells(text) + 16 <= size.cols) text += " · Ctrl+T 详情";
    rows.push_back(text);
    return rows;
}

void SessionScreen::start_tool(const std::string& name, const std::string& target) {
    action_ = one_line(name) + (target.empty() ? "" : "  " + one_line(target, 512));
    dirty_ = true;
    if (name == "shell") refresh(true);
}

void SessionScreen::finish_tool(const std::string& name, const std::string& target, const Json& result) {
    const auto duration = result.at("duration_ms").get<int64_t>();
    const auto& status = result.at("status");
    const bool ok = status == "ok";
    const auto& body = result.at("content").get_ref<const std::string&>();
    auto info = one_line(name) + (target.empty() ? "" : "  " + one_line(target, 1024));
    auto timing = "  ·  " + std::to_string(duration) + " ms";
    auto outcome = ok ? "✓ " : status == "denied" ? "◇ 拒绝 " : "× ";
    std::string error, output;
    if (name == "shell" || !ok) {
        auto first = body.find('\n');
        auto head = body.substr(0, first);
        bool code = name == "shell" && (head.starts_with("exit ") || head.starts_with("signal "));
        if (code) {
            timing += "  ·  " + (head.starts_with("exit ") ? "退出码 " + head.substr(5) : head);
        }
        output = printable(clip(code ? std::string_view(body).substr(first == body.npos ? body.size() : first + 1)
                                     : std::string_view(body), 4096));
        if (!ok) {
            auto first_line = trim(output);
            error = line(first_line.substr(0, first_line.find('\n')), TerminalSize{}.cols - 6);
        }
    }
    const bool wave = name == "spawn_unit" && !meta_.at("last_units").empty() &&
                      (ok || Json::parse(body, nullptr, false).contains("reports"));
    if (events_.size() == 64) events_.pop_front();
    events_.push_back(outcome + info + timing + (output.empty() || wave ? "" : "\n" + output));
    action_.clear();
    if (name == "read_file" && ok) {
        // Only merge the adjacent, committed transcript row. A message or
        // failure in between must never be overwritten by the next read.
        if (read_count_ && !history_.empty() && history_.back() == read_line_ && partial_.empty()) {
            bytes_ -= history_.back().size();
            history_.pop_back();
            pending_ = 0;
        } else {
            read_count_ = 0;
            read_ms_ = 0;
            read_names_.clear();
        }
        if (++read_count_ <= 3)
            read_names_ += (read_count_ == 1 ? "" : "、") + line(target, 28);
        read_ms_ += duration;
        read_line_ = "  ✓ 已读 " + std::to_string(read_count_) + " 项  ·  " + read_names_ +
                     (read_count_ > 3 ? " 等" : "") + "  ·  " + std::to_string(read_ms_) + " ms";
        std::cerr << read_line_ << "\n";
    } else {
        read_count_ = 0;
        if (!wave) {
            std::cerr << "  " << outcome << line(info, std::max(18, TerminalSize{}.cols - cells(timing) - 4))
                      << timing << "\n";
            if (!error.empty()) std::cerr << "    ↳ " << error << "\n";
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
    for (const auto* key : {"last_units", "active_units"}) {
        const auto& units = meta_.at(key);
        for (const auto& u : units) {
            add("第 " + std::to_string(u.value("wave_index", 0)) + " 波  ·  " + unit_phase(u) +
                "  " + u.value("name", "") + "  ·  " + unit_route(u));
            brief(u, "任务", "task");
            for (const auto& path : u.value("files", Json::array())) add("  范围  " + path.get<std::string>());
            if (u.contains("recent_tools")) {
                for (const auto& t : u.at("recent_tools")) {
                    auto status = t.value("status", "");
                    auto label = status == "ok" ? "成功" : status == "running" ? "运行中" :
                                 status == "error" ? "失败" : status == "denied" ? "已拒绝" :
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
    else if (rows.size() == 1) add("暂无工具记录");
    for (const auto& text : expanded) add(text);
    return rows;
}
} // namespace kilncode
