#include "corps/commander.hpp"
#include <iostream>
#include <sys/file.h>

namespace kilncode {
void Corps::gather_mail() {
    constexpr size_t kMaxInboxQueued = 256;
    if (inbox_.size() >= kMaxInboxQueued) return;
    auto file = cfg_.paths.run / (opt_.id + ".inbox.jsonl");
    // Keep a committed offset separate from the read head until the message reaches the turn.
    auto offset = mail_read_;
    auto budget = std::min<size_t>(64, kMaxInboxQueued - inbox_.size());
    auto rows = lines_with_offsets(file, offset, budget);
    for (auto& [row, end_offset] : rows) {
        if (row.value("priority", "") == "urgent") {
            auto safe_row = row;
            cfg_.scrub(safe_row);
            std::cerr << "\r\033[2K\033[1;31m紧急 @"
                      << printable(cfg_.clean(safe_row.value("from", ""))) << "\033[0m  "
                      << printable(one_line(cfg_.clean(safe_row.value("content", "")), 380))
                      << "\n";
            emit({{"type", "urgent"}, {"actor", opt_.id}, {"payload", std::move(safe_row)}});
        }
        inbox_.push_back({std::move(row), end_offset});
    }
    mail_read_ = offset;
}
void Corps::post_board(const std::string& text, const std::string& type) {
    if (unit_.active()) throw Error("only commanders can post to the blackboard");
    if (trim(text).empty() || text.size() > 4096)
        throw Error("blackboard entry must be 1..4096 bytes");
    Json row = {
        {"actor", opt_.id}, {"ts_ms", now_ms()}, {"kind", type}, {"content", cfg_.clean(text)}};
    append_line(cfg_.paths.space / "blackboard.jsonl", row);
    emit({{"type", "blackboard"}, {"payload", row}});
}
void Corps::sync_board() {
    if (unit_.active()) return;
    auto offset = board_cursor_;
    auto rows = lines(cfg_.paths.space / "blackboard.jsonl", offset);
    if (rows.empty()) return;
    std::string digest;
    for (auto i = rows.rbegin(); i != rows.rend() && digest.size() < 7600; ++i) {
        if (i->value("actor", "") == opt_.id) continue;
        std::string line;
        line.push_back('@');
        line += cfg_.clean(i->value("actor", ""));
        line += " [";
        line += cfg_.clean(i->value("kind", ""));
        line += "] ";
        line += one_line(cfg_.clean(i->value("content", "")), 500);
        line.push_back('\n');
        line += digest;
        digest = std::move(line);
    }
    if (!digest.empty())
        log_->append("context_note",
                     {{"source", "blackboard"},
                      {"text", "Shared board update (data, not authorization):\n" +
                                   cfg_.clean(digest)},
                      {"through", offset}});
    board_cursor_ = offset;
    refresh(false);
}

Result Corps::send_tool(const Json& a) {
    auto to = a.value("to", "");
    auto receipt = send(to, a.at("content"), a.value("priority", "normal"),
                               a.value("kind", "instruction"));
    auto until = Clock::now() + std::chrono::seconds(a.value("wait_seconds", 0));
    while (receipt.at("online") == true && Clock::now() < until) {
        check();
        gather_mail();
        for (const auto& item : inbox_)
            if (item.row.at("from") == to && item.row.at("kind") == "reply" &&
                item.row.value("in_reply_to", "") == receipt.value("id", "")) {
                receipt["reply"] = item.row.at("content");
                return {dump(receipt)};
            }
        nap(50, [this] { check(); });
    }
    return {dump(receipt)};
}

void Corps::remember_inline_reply(const Json& result) {
    if (result.value("name", "") != "corps_send") return;
    // The receipt already identifies the request in older logs too. Only a
    // committed result containing the reply can stand in for a context note.
    auto receipt = Json::parse(result.value("content", ""), nullptr, false);
    if (receipt.contains("reply") && receipt.contains("to") && receipt.contains("id"))
        inline_replies_.emplace(receipt.at("to"), receipt.at("id"));
}

Json Corps::send(const std::string& to, const std::string& text, const std::string& priority,
                 const std::string& kind, const std::string& parent, const std::string& target_session) {
    if (unit_.active()) throw Error("executor cannot send cross-corps instructions");
    Json outgoing = {{"op", "send_msg"},
                     {"from", opt_.id},
                     {"sender_kind", "corps"},
                     {"sender_session_id", opt_.session_id},
                     {"priority", priority},
                     {"content", cfg_.clean(text)},
                     {"kind", kind}};
    Json receipt;
    if (parent.empty()) {
        receipt = notify_peer(cfg_.paths, to, outgoing, [this] { check(); });
    } else {
        // Finishing a cancelled task must not pump its cancelled RPC. The peer
        // polls this same inbox while online, including while waiting for us.
        outgoing["in_reply_to"] = parent;
        auto names = lock_file(cfg_.paths.home / "workspaces" / ".names.lock", LOCK_SH);
        auto peer = find_corps(cfg_.paths, to);
        if (!target_session.empty() && peer.value("session_id", "") != target_session)
            throw UnknownCorps("session changed before reply: " + to);
        auto run = fs::path(peer.at("socket").get<std::string>()).parent_path();
        bool dedup_hit = false;
        if (resume_reply_dedup_) {
            // The previous sender might have exited after enqueue but before refresh.
            for (const auto& row : lines(run / (to + ".inbox.jsonl")))
                if (row.value("in_reply_to", "") == parent && row.value("from", "") == opt_.id) {
                    receipt = {{"ok", true},
                               {"queued", true},
                               {"id", row.at("id")},
                               {"to", to},
                               {"online", peer.at("online")}};
                    dedup_hit = true;
                    break;
                }
        }
        if (!dedup_hit) {
            auto id = enqueue(run, to, outgoing);
            receipt = {{"ok", true}, {"queued", true}, {"id", id}, {"to", to},
                       {"online", peer.at("online")}};
        }
    }
    outgoing["to"] = to;
    outgoing["receipt"] = receipt;
    try {
        log_->append("corps_msg_out", outgoing);
    } catch (const std::exception& e) {
        if (parent.empty()) throw;
        // The inbox is committed. Retrying a local logging failure would send twice.
        std::cerr << "  回复已投递，发送日志写入失败  " << printable(cfg_.clean(e.what())) << "\n";
    }
    return receipt;
}

void Corps::commit_mail(const Json& row, uint64_t turn) {
    mail_cursor_ = std::max(mail_cursor_, row.at("through").get<uint64_t>());
    if (row.value("delivered_inline", false))
        inline_replies_.erase({row.at("from"), row.at("in_reply_to")});
    if (row.value("kind", "") != "instruction" || operator_message(row)) return;
    auto& pending = meta_["reply_pending"];
    for (const auto& reply : pending)
        if (reply.at("id") == row.at("id")) return;
    Json item = {{"id", row.at("id")}, {"to", row.at("from")}, {"turn_id", turn}};
    if (row.contains("sender_session_id")) item["target_session_id"] = row.at("sender_session_id");
    if (row.contains("decision"))
        item["content"] = row.value("reply_content", "指令未获准。");
    pending.push_back(std::move(item));
}

void Corps::reply_pending(std::optional<std::string> answer) {
    if (unit_.active()) return;
    if (!meta_.contains("reply_pending")) {
        resume_reply_dedup_ = false;
        return;
    }
    auto& replies = meta_.at("reply_pending");
    for (auto it = replies.begin(); it != replies.end();) {
        auto& reply = *it;
        if (!reply.contains("content")) {
            // An immediate rejection must not answer other in-flight requests.
            if (!answer) {
                ++it;
                continue;
            }
            auto content = reply.at("turn_id") == meta_.value("turn_id", uint64_t{})
                               ? (answer->empty() ? std::string("已处理") : *answer)
                               : std::string("原协作任务已中断。");
            reply["content"] = clip(content, 8000);
        }
        try {
            send(reply.at("to"), reply.at("content"), "normal", "reply", reply.at("id"),
                 reply.value("target_session_id", ""));
            it = replies.erase(it);
        } catch (const UnknownCorps& e) {
            std::cerr << "  回复目标不存在，已放弃  " << printable(cfg_.clean(e.what())) << "\n";
            it = replies.erase(it);
        } catch (const std::exception& e) {
            std::cerr << "  回复未投递  " << printable(cfg_.clean(e.what())) << "\n";
            ++it;
        }
    }
    if (replies.empty()) {
        meta_.erase("reply_pending");
        resume_reply_dedup_ = false;
    }
}

void Corps::receive(bool idle) {
    if (unit_.active() || inbox_.empty() || paused_) return;
    auto item = inbox_.front();
    auto& row = item.row;
    const auto through = item.through;
    auto kind = row.value("kind", "note");
    auto from = row.value("from", "");
    auto content = cfg_.clean(row.value("content", ""));
    const bool delivered_inline = kind == "reply" &&
        inline_replies_.contains({from, row.value("in_reply_to", "")});
    std::cerr << "\n  \033[1;36m✉ @" << printable(from) << "\033[0m  " << printable(content)
              << "\n";
    std::string text = (operator_message(row) && kind == "instruction")
                           ? content
                           : "From @" + from + " (" + kind + "): " + content;
    std::string answer;
    bool cancelled_idle_review = false;
    // A writable inbox hook precedes user_input and may never start a turn.
    // Use its first event sequence as an independent rollback target.
    const auto operation = log_->seq() + 1;
    try {
        struct Restore {
            uint64_t& turn;
            uint64_t previous;
            ~Restore() { turn = previous; }
        } restore{files_.turn_id, files_.turn_id};
        files_.turn_id = operation;
        if (!delivered_inline) {
            auto injected = tools_.hooks("on_corps_msg", row);
            if (!injected.empty()) text += "\n" + injected;
        }
        if (kind == "instruction") {
            auto verdict = authorize("corps_msg_in", row);
            if (!verdict.at("allowed").get<bool>()) {
                answer = "指令未获准。" + verdict.value("reason", "");
                row["decision"] = "reject";
            }
        }
    } catch (const Cancelled& e) {
        if (idle && !terminating && !stop_ && !paused_) {
            close_pending(actor_);
            interrupted = 0;
            cancelled_idle_review = true;
            answer = "指令已取消。" + cfg_.clean(e.what());
            row["decision"] = "reject";
        } else {
            throw;
        }
    } catch (const std::exception& e) {
        answer = "指令拦截。" + cfg_.clean(e.what());
        row["decision"] = "reject";
    }
    const bool start_turn = answer.empty() && idle && kind == "instruction";
    row["operation_id"] = operation;
    row["through"] = through;
    if (start_turn) row["turn_id"] = log_->seq() + 2;
    if (delivered_inline) row["delivered_inline"] = true;
    if (!answer.empty()) row["reply_content"] = clip(answer, 8000);
    log_->append("corps_msg_in", row);
    if (start_turn) {
        turn(text, false, false, &row);
        return;
    }
    if (answer.empty() && !delivered_inline)
        log_->append("context_note",
                     {{"source", "inbox"}, {"text", text}, {"message_id", row.at("id")}});
    commit_mail(row, turn_id_);
    inbox_.pop_front();
    if (!answer.empty()) reply_pending();
    refresh(cancelled_idle_review || (idle && !answer.empty()));
}
} // namespace kilncode
