#include "protocol/adapters_internal.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>

namespace kilncode::protocol_detail {

// All supplied identifiers must describe one slot. Only item events create
// slots. An argument event without any identifier can target a sole slot.
size_t Decoder::tool_slot(const Json& e, const Json& item) {
    std::optional<int64_t> index;
    if (e.contains("output_index") && e.at("output_index").is_number_integer())
        index = e.at("output_index").get<int64_t>();
    auto item_id = str_or(item, "id", str_or(e, "item_id"));
    auto call_id = str_or(item, "call_id", str_or(e, "call_id"));

    std::optional<size_t> pos;
    auto match = [&](const auto& slots, const auto& key) {
        auto it = slots.find(key);
        if (it == slots.end()) return;
        if (pos && *pos != it->second) throw TransportError("conflicting tool call identity");
        pos = it->second;
    };
    if (index) match(by_output_index_, *index);
    if (!item_id.empty()) match(by_item_id_, item_id);
    if (!call_id.empty()) match(by_call_id_, call_id);
    if (!pos && item.is_null()) {
        if (!index && item_id.empty() && call_id.empty() && tool_slots_.size() == 1) return 0;
        throw TransportError("unknown tool arguments target");
    }
    if (!pos) {
        pos = tool_slots_.size();
        tool_slots_.emplace_back();
    }
    auto& slot = tool_slots_[*pos];
    if ((index && slot.output_index && index != slot.output_index) ||
        (!item_id.empty() && !slot.item_id.empty() && item_id != slot.item_id) ||
        (!call_id.empty() && !slot.call_id.empty() && call_id != slot.call_id))
        throw TransportError("conflicting tool call identity");
    if (index) {
        slot.output_index = index;
        by_output_index_[*index] = *pos;
    }
    if (!item_id.empty()) {
        slot.item_id = std::move(item_id);
        by_item_id_[slot.item_id] = *pos;
    }
    if (!call_id.empty()) {
        slot.call_id = std::move(call_id);
        by_call_id_[slot.call_id] = *pos;
    }
    return *pos;
}

void Decoder::maybe_notify_tool_call_done(ToolSlot& slot) {
    if (!on_tool_call_done_ || slot.prefetch_emitted) return;
    if (str_or(slot.item, "status", "completed") != "completed") return;
    auto name = str_or(slot.item, "name");
    auto call_id = str_or(slot.item, "call_id", slot.call_id);
    if (name.empty() || call_id.empty()) return;
    Json args;
    if (slot.item.contains("arguments") && !slot.item["arguments"].is_null()) {
        const auto& raw_args = slot.item.at("arguments");
        if (raw_args.is_object()) {
            args = raw_args;
        } else if (raw_args.is_string()) {
            auto trimmed = trim(raw_args.get<std::string>());
            if (trimmed.empty()) {
                args = Json::object();
            } else {
                auto parsed = Json::parse(trimmed, nullptr, false);
                if (!parsed.is_object()) return;
                args = std::move(parsed);
            }
        } else {
            return;
        }
    } else if (!slot.streamed_args.empty()) {
        auto trimmed = trim(slot.streamed_args);
        if (trimmed.empty()) {
            args = Json::object();
        } else {
            auto parsed = Json::parse(trimmed, nullptr, false);
            if (!parsed.is_object()) return;
            args = std::move(parsed);
        }
    } else {
        args = Json::object();
    }
    slot.prefetch_emitted = true;
    on_tool_call_done_(Json{{"id", std::move(call_id)},
                            {"name", std::move(name)},
                            {"arguments", std::move(args)}});
}

size_t Decoder::message_slot(const Json& e, const Json& item) {
    std::optional<int64_t> index;
    if (e.contains("output_index") && e.at("output_index").is_number_integer())
        index = e.at("output_index").get<int64_t>();
    auto item_id = str_or(item, "id", str_or(e, "item_id"));

    std::optional<size_t> pos;
    if (index) {
        if (auto it = msg_by_output_index_.find(*index); it != msg_by_output_index_.end())
            pos = it->second;
    }
    if (!pos && !item_id.empty()) {
        if (auto it = msg_by_item_id_.find(item_id); it != msg_by_item_id_.end()) pos = it->second;
    }
    if (!pos && message_slots_.size() == 1 && !message_slots_[0].output_index &&
        message_slots_[0].item_id.empty()) {
        pos = 0;
    }
    if (!pos) {
        pos = message_slots_.size();
        message_slots_.emplace_back();
    }
    auto& slot = message_slots_[*pos];
    if (index && !slot.output_index) {
        slot.output_index = index;
        msg_by_output_index_[*index] = *pos;
    }
    if (!item_id.empty() && slot.item_id.empty()) {
        slot.item_id = std::move(item_id);
        msg_by_item_id_[slot.item_id] = *pos;
    }
    return *pos;
}

size_t Decoder::message_slot_for_delta(const Json& e) {
    std::optional<int64_t> index;
    if (e.contains("output_index") && e.at("output_index").is_number_integer())
        index = e.at("output_index").get<int64_t>();
    auto item_id = str_or(e, "item_id");

    if (index) {
        if (auto it = msg_by_output_index_.find(*index); it != msg_by_output_index_.end())
            return it->second;
    }
    if (!item_id.empty()) {
        if (auto it = msg_by_item_id_.find(item_id); it != msg_by_item_id_.end())
            return it->second;
    }
    if (!index && item_id.empty()) {
        if (!message_slots_.empty()) return message_slots_.size() - 1;
        message_slots_.emplace_back();
        return 0;
    }
    return message_slot(e);
}

void Decoder::emit_message_delta(size_t pos, const std::string& chunk) {
    if (chunk.empty()) return;
    auto& slot = message_slots_[pos];
    if (slot.phase == "final_answer" && emitted_commentary_to_output_ && !emitted_final_to_output_) {
        if (last_output_tail_ != "\n\n") emit_raw_output("\n\n");
    }
    slot.streamed_text += chunk;
    if (slot.phase == "commentary")
        emitted_commentary_to_output_ = true;
    else if (slot.phase == "final_answer")
        emitted_final_to_output_ = true;
    emit_raw_output(chunk);
    emit_delta(chunk, true);
}

void Decoder::reconcile_output_text_part(const Json& e, const std::string& full_part) {
    if (full_part.empty()) return;
    const size_t pos = message_slot_for_delta(e);
    auto& slot = message_slots_[pos];
    const int64_t cidx = (e.contains("content_index") && e.at("content_index").is_number_integer())
                             ? e.at("content_index").get<int64_t>()
                             : 0;
    auto& part_streamed = slot.streamed_parts[cidx];
    if (!full_part.starts_with(part_streamed))
        throw TransportError("final text conflicts with streamed output");
    const auto suffix = full_part.substr(part_streamed.size());
    part_streamed = full_part;
    slot.done_parts[cidx] = full_part;
    emit_message_delta(pos, suffix);
}

void Decoder::reconcile_summary_text(int64_t summary_index, const std::string& full_summary) {
    if (full_summary.empty()) return;
    auto& streamed = summary_streamed_[summary_index];
    if (full_summary.size() > streamed.size() && full_summary.starts_with(streamed)) {
        const auto suffix = full_summary.substr(streamed.size());
        streamed = full_summary;
        has_reasoning_summary_ = true;
        summary_part_has_text_ = true;
        reasoning_tokens_est_ += static_cast<int64_t>((suffix.size() + 3) / 4);
        emit_delta(suffix, false, suffix);
    }
}

bool Decoder::reconcile_responses_messages(const Json& items, bool allow_refusal_abort) {
    struct TerminalMsg {
        std::string item_id;
        std::string phase;
        std::string text;
        bool has_output_text = false;
    };
    std::vector<TerminalMsg> term_msgs;
    bool had_terminal_text = false;
    for (const auto& item : items) {
        if (!item.is_object() || str_or(item, "type") != "message") continue;
        TerminalMsg tm;
        tm.item_id = str_or(item, "id");
        tm.phase = str_or(item, "phase");
        for (const auto& part : arr_or(item, "content")) {
            auto pt = str_or(part, "type");
            if (pt == "output_text") {
                tm.text += str_or(part, "text");
                tm.has_output_text = true;
                had_terminal_text = true;
            }
            if (pt == "refusal") {
                if (allow_refusal_abort) return false;
                stop_reason_ = "refusal";
            }
        }
        term_msgs.push_back(std::move(tm));
    }

    // Backfill phase information between streamed message slots and terminal items.
    for (size_t i = 0; i < term_msgs.size(); ++i) {
        auto& tm = term_msgs[i];
        std::optional<size_t> matched;
        if (!tm.item_id.empty()) {
            if (auto it = msg_by_item_id_.find(tm.item_id); it != msg_by_item_id_.end())
                matched = it->second;
        }
        if (!matched && term_msgs.size() == message_slots_.size()) matched = i;
        if (matched) {
            auto& slot = message_slots_[*matched];
            if (tm.phase.empty() && !slot.phase.empty())
                tm.phase = slot.phase;
            else if (!tm.phase.empty() && slot.phase.empty())
                slot.phase = tm.phase;
        }
    }

    // Sort streamed message slots in deterministic output_index / insertion order.
    std::vector<size_t> slot_order(message_slots_.size());
    for (size_t i = 0; i < slot_order.size(); ++i) slot_order[i] = i;
    std::stable_sort(slot_order.begin(), slot_order.end(), [&](size_t a, size_t b) {
        const auto& x = message_slots_[a].output_index;
        const auto& y = message_slots_[b].output_index;
        if (x.has_value() != y.has_value()) return x.has_value();
        return x < y;
    });

    std::string streamed_commentary, streamed_final, streamed_other, streamed_all;
    std::string slot_commentary, slot_final, slot_other, slot_all;
    std::set<std::string> slot_phases;
    for (size_t idx : slot_order) {
        const auto& slot = message_slots_[idx];
        const std::string& effective = slot.has_done_text ? slot.done_text : slot.streamed_text;
        streamed_all += slot.streamed_text;
        slot_all += effective;
        if (!slot.phase.empty() && (!effective.empty() || !slot.streamed_text.empty()))
            slot_phases.insert(slot.phase);
        if (slot.phase == "commentary") {
            streamed_commentary += slot.streamed_text;
            slot_commentary += effective;
        } else if (slot.phase == "final_answer") {
            streamed_final += slot.streamed_text;
            slot_final += effective;
        } else {
            streamed_other += slot.streamed_text;
            slot_other += effective;
        }
    }

    if (!had_terminal_text) {
        if (!slot_commentary.empty() && !slot_final.empty() && slot_other.empty()) {
            commentary_ = std::move(slot_commentary);
            text_ = std::move(slot_final);
            phase_ = "final_answer";
        } else {
            text_ = std::move(slot_all);
            commentary_.clear();
            if (slot_phases.size() == 1)
                phase_ = *slot_phases.begin();
            else if (slot_phases.contains("final_answer"))
                phase_ = "final_answer";
            else
                phase_.clear();
        }
        return true;
    }

    std::string term_commentary, term_final, term_other, term_all;
    std::set<std::string> term_phases;
    for (const auto& tm : term_msgs) {
        if (!tm.has_output_text) continue;
        term_all += tm.text;
        if (!tm.phase.empty() && !tm.text.empty()) term_phases.insert(tm.phase);
        if (tm.phase == "commentary")
            term_commentary += tm.text;
        else if (tm.phase == "final_answer")
            term_final += tm.text;
        else
            term_other += tm.text;
    }

    if (!term_commentary.empty() && !term_final.empty() && term_other.empty()) {
        if (streamed_other.empty()) {
            if (!term_commentary.starts_with(streamed_commentary) ||
                !term_final.starts_with(streamed_final))
                throw TransportError("final text conflicts with streamed output");
            const auto comm_suffix = term_commentary.substr(streamed_commentary.size());
            if (!comm_suffix.empty()) {
                if (emitted_final_to_output_)
                    throw TransportError("final text conflicts with streamed output");
                emit_raw_output(comm_suffix);
                emit_delta(comm_suffix, true);
                emitted_commentary_to_output_ = true;
            }
            const auto final_suffix = term_final.substr(streamed_final.size());
            if (!final_suffix.empty()) {
                if (emitted_commentary_to_output_ && !emitted_final_to_output_ &&
                    last_output_tail_ != "\n\n")
                    emit_raw_output("\n\n");
                emit_raw_output(final_suffix);
                emit_delta(final_suffix, true);
                emitted_final_to_output_ = true;
            }
        } else {
            if (!term_all.starts_with(streamed_all))
                throw TransportError("final text conflicts with streamed output");
            const auto suffix = term_all.substr(streamed_all.size());
            if (!suffix.empty()) {
                emit_raw_output(suffix);
                emit_delta(suffix, true);
            }
        }
        commentary_ = std::move(term_commentary);
        text_ = std::move(term_final);
        phase_ = "final_answer";
        return true;
    }

    if (!term_all.starts_with(streamed_all))
        throw TransportError("final text conflicts with streamed output");
    const auto suffix = term_all.substr(streamed_all.size());
    if (!suffix.empty()) {
        emit_raw_output(suffix);
        emit_delta(suffix, true);
    }
    text_ = std::move(term_all);
    commentary_.clear();
    if (term_phases.size() == 1)
        phase_ = *term_phases.begin();
    else if (term_phases.contains("final_answer"))
        phase_ = "final_answer";
    else
        phase_.clear();
    return true;
}

bool Decoder::try_finish_incomplete_max_tokens(const Json& response) {
    if (!tool_slots_.empty()) return false;
    auto items = arr_or(response, "output");
    std::set<std::string> seen_reasoning_ids;
    bool had_output_reasoning = false, had_output_text = false;
    std::string candidate_text;
    Json pending_opaque = Json::array();
    for (const auto& item : items) {
        if (!item.is_object()) continue;
        auto itype = str_or(item, "type");
        if (itype == "function_call") return false;
        if (itype == "reasoning") {
            had_output_reasoning = true;
            auto rid = str_or(item, "id");
            if (!rid.empty()) seen_reasoning_ids.insert(rid);
            pending_opaque.push_back(item);
        } else if (itype == "message") {
            for (const auto& part : arr_or(item, "content")) {
                auto pt = str_or(part, "type");
                if (pt == "output_text") {
                    candidate_text += str_or(part, "text");
                    had_output_text = true;
                }
                if (pt == "refusal") return false;
            }
        }
    }
    if (!had_output_text) {
        for (const auto& slot : message_slots_)
            candidate_text += slot.has_done_text ? slot.done_text : slot.streamed_text;
    }
    if (trim(candidate_text).empty()) return false;
    if (!reconcile_responses_messages(items, true)) return false;
    if (trim(text_).empty()) return false;
    usage(response);
    emit_usage(false);
    for (auto& item : pending_opaque) opaque_.push_back(std::move(item));
    for (const auto& r : done_reasoning_) {
        auto rid = str_or(r, "id");
        if (!rid.empty() ? !seen_reasoning_ids.contains(rid) : !had_output_reasoning)
            opaque_.push_back(r);
    }
    stop_reason_ = "max_output_tokens";
    finished_ = true;
    return true;
}

void Decoder::responses(const Json& response) {
    const auto status = str_or(response, "status", "completed");
    if (status != "completed") {
        if (status == "incomplete" &&
            str_or(obj_or(response, "incomplete_details"), "reason") == "max_output_tokens") {
            if (try_finish_incomplete_max_tokens(response)) return;
            Json detail = response.contains("incomplete_details")
                              ? response.at("incomplete_details")
                              : Json(nullptr);
            throw Error("response.incomplete: " + clean_error(dump(detail)));
        }
        throw Error("API response did not complete");
    }
    usage(response);
    emit_usage(false);
    auto items = arr_or(response, "output");
    const size_t streamed = tool_slots_.size();
    std::vector<size_t> order;
    std::set<std::string> seen_call_ids;
    std::set<std::string> seen_reasoning_ids;
    bool had_output_reasoning = false;
    for (const auto& item : items) {
        if (!item.is_object()) continue;
        auto itype = str_or(item, "type");
        if (itype == "function_call") {
            auto cid = str_or(item, "call_id");
            if (cid.empty() || !seen_call_ids.insert(cid).second)
                throw Error("empty or duplicate tool call identifier");
            auto pos = tool_slot(Json::object(), item);
            auto& slot = tool_slots_[pos];
            slot.item = item;
            if (str_or(item, "status", "completed") == "completed" &&
                item.contains("arguments") && !item["arguments"].is_null() &&
                (!item["arguments"].is_string() ||
                 !trim(item["arguments"].get<std::string>()).empty())) {
                slot.done = true;
            }
            order.push_back(pos);
        } else if (itype == "reasoning") {
            had_output_reasoning = true;
            auto rid = str_or(item, "id");
            if (!rid.empty()) seen_reasoning_ids.insert(rid);
            opaque_.push_back(item);
        }
    }
    for (size_t i = 0; i < streamed; ++i) {
        if (!tool_slots_[i].done) throw TransportError("incomplete function arguments");
    }
    for (const auto& r : done_reasoning_) {
        auto rid = str_or(r, "id");
        if (!rid.empty() ? !seen_reasoning_ids.contains(rid) : !had_output_reasoning)
            opaque_.push_back(r);
    }
    // A complete terminal list defines its own order. A sparse one can update
    // known slots, but must not move them ahead of omitted predecessors.
    if (order.size() != tool_slots_.size()) {
        if (streamed != tool_slots_.size())
            throw TransportError("ambiguous partial tool call order");
        order.resize(streamed);
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            const auto& x = tool_slots_[a].output_index;
            const auto& y = tool_slots_[b].output_index;
            if (x.has_value() != y.has_value()) return x.has_value();
            return x < y;
        });
    }
    for (size_t pos : order) {
        const auto& slot = tool_slots_[pos];
        const auto& item = slot.item;
        if (str_or(item, "status", "completed") != "completed")
            throw Error("incomplete tool call");
        Json args = item.contains("arguments") ? item.at("arguments") : Json(nullptr);
        bool args_empty =
            args.is_null() || (args.is_string() && trim(args.get<std::string>()).empty());
        if (args_empty && !slot.streamed_args.empty()) args = slot.streamed_args;
        call(item, std::move(args));
    }
    reconcile_responses_messages(items, false);
    finished_ = true;
}

void Decoder::responses_event(const std::string& type, const Json& e) {
    if (type == "response.created" || type == "response.in_progress") {
        emit_phase(StreamPhase::Connecting);
        if (e.contains("response") && e["response"].is_object() &&
            e["response"].contains("usage") && e["response"]["usage"].is_object()) {
            usage(e["response"]);
            emit_usage(false);
        }
    } else if (type == "response.output_text.delta") {
        emit_phase(StreamPhase::Responding);
        auto chunk = str_or(e, "delta");
        if (!chunk.empty()) {
            const size_t pos = message_slot_for_delta(e);
            const int64_t cidx =
                (e.contains("content_index") && e.at("content_index").is_number_integer())
                    ? e.at("content_index").get<int64_t>()
                    : 0;
            message_slots_[pos].streamed_parts[cidx] += chunk;
            emit_message_delta(pos, chunk);
        }
    } else if (type == "response.output_text.done") {
        emit_phase(StreamPhase::Responding);
        reconcile_output_text_part(e, str_or(e, "text"));
    } else if (type == "response.content_part.added") {
        emit_phase(StreamPhase::Responding);
        if (e.contains("part") && e["part"].is_object()) {
            const auto& part = e.at("part");
            auto pt = str_or(part, "type");
            if (pt == "output_text") {
                auto initial = str_or(part, "text");
                if (!initial.empty()) {
                    const size_t pos = message_slot_for_delta(e);
                    const int64_t cidx =
                        (e.contains("content_index") && e.at("content_index").is_number_integer())
                            ? e.at("content_index").get<int64_t>()
                            : 0;
                    if (message_slots_[pos].streamed_parts[cidx].empty()) {
                        message_slots_[pos].streamed_parts[cidx] = initial;
                        emit_message_delta(pos, initial);
                    }
                }
            } else if (pt == "refusal") {
                stop_reason_ = "refusal";
            }
        }
    } else if (type == "response.content_part.done") {
        if (e.contains("part") && e["part"].is_object()) {
            const auto& part = e.at("part");
            auto pt = str_or(part, "type");
            if (pt == "output_text") {
                emit_phase(StreamPhase::Responding);
                reconcile_output_text_part(e, str_or(part, "text"));
            } else if (pt == "refusal") {
                stop_reason_ = "refusal";
            }
        }
    } else if (type == "response.refusal.delta" || type == "response.refusal.done") {
        stop_reason_ = "refusal";
    } else if (type == "response.reasoning_summary_part.added") {
        emit_summary_break();
    } else if (type == "response.reasoning_summary_part.done") {
        emit_phase(StreamPhase::Thinking);
        if (e.contains("part") && e["part"].is_object() &&
            str_or(e.at("part"), "type") == "summary_text") {
            const int64_t sidx =
                (e.contains("summary_index") && e.at("summary_index").is_number_integer())
                    ? e.at("summary_index").get<int64_t>()
                    : 0;
            reconcile_summary_text(sidx, str_or(e.at("part"), "text"));
        }
    } else if (type == "response.reasoning_summary_text.delta") {
        emit_phase(StreamPhase::Thinking);
        auto chunk = str_or(e, "delta");
        if (!chunk.empty()) {
            const int64_t sidx =
                (e.contains("summary_index") && e.at("summary_index").is_number_integer())
                    ? e.at("summary_index").get<int64_t>()
                    : 0;
            summary_streamed_[sidx] += chunk;
            has_reasoning_summary_ = true;
            summary_part_has_text_ = true;
            reasoning_tokens_est_ += static_cast<int64_t>((chunk.size() + 3) / 4);
            emit_delta(chunk, false, chunk);
        }
    } else if (type == "response.reasoning_summary_text.done") {
        emit_phase(StreamPhase::Thinking);
        const int64_t sidx =
            (e.contains("summary_index") && e.at("summary_index").is_number_integer())
                ? e.at("summary_index").get<int64_t>()
                : 0;
        reconcile_summary_text(sidx, str_or(e, "text"));
    } else if (type == "response.reasoning_text.delta" || type == "response.reasoning.delta") {
        // Never copy raw chain-of-thought into visible output or reasoning_summary.
        emit_phase(StreamPhase::Thinking);
        auto chunk = str_or(e, "delta");
        if (!chunk.empty()) {
            reasoning_tokens_est_ += static_cast<int64_t>((chunk.size() + 3) / 4);
            emit_delta(chunk, false);
        }
    } else if (type == "response.reasoning_text.done" || type == "response.reasoning.done") {
        emit_phase(StreamPhase::Thinking);
        if (reasoning_tokens_est_ == 0) {
            auto full_r = str_or(e, "text");
            if (!full_r.empty()) {
                reasoning_tokens_est_ += static_cast<int64_t>((full_r.size() + 3) / 4);
                emit_delta(full_r, false);
            }
        }
    } else if (type == "response.output_item.added" && e.contains("item") &&
               e["item"].is_object()) {
        auto item = e.at("item");
        auto itype = str_or(item, "type");
        if (itype == "reasoning") {
            summary_streamed_.clear();
            emit_phase(StreamPhase::Thinking);
        } else if (itype == "message") {
            emit_phase(StreamPhase::Responding);
            const size_t pos = message_slot(e, item);
            auto phase = str_or(item, "phase");
            if (!phase.empty()) message_slots_[pos].phase = std::move(phase);
            std::string initial;
            for (const auto& part : arr_or(item, "content")) {
                auto pt = str_or(part, "type");
                if (pt == "output_text") initial += str_or(part, "text");
                if (pt == "refusal") stop_reason_ = "refusal";
            }
            if (!initial.empty() && message_slots_[pos].streamed_text.empty()) {
                message_slots_[pos].streamed_parts[0] = initial;
                emit_message_delta(pos, initial);
            }
        } else if (itype == "function_call") {
            emit_phase(StreamPhase::PreparingTool, str_or(item, "name"));
            size_t pos = tool_slot(e, item);
            auto& slot = tool_slots_[pos];
            auto initial_args = str_or(item, "arguments");
            if (slot.streamed_args.empty() && !initial_args.empty())
                slot.streamed_args = initial_args;
            item["arguments"] = slot.streamed_args;
            slot.item = std::move(item);
        }
    } else if (type == "response.function_call_arguments.delta") {
        auto& slot = tool_slots_[tool_slot(e)];
        auto chunk = str_or(e, "delta");
        slot.streamed_args += chunk;
        slot.item["arguments"] = slot.streamed_args;
        if (!chunk.empty() && !slot.target_emitted && slot.streamed_args.size() <= 16384) {
            auto name = str_or(slot.item, "name");
            if (auto key = tool_target_key(name); !key.empty()) {
                auto target = peek_json_string_field(slot.streamed_args, key);
                if (!target.empty()) {
                    slot.target_emitted = true;
                    emit_phase(StreamPhase::PreparingTool, name, std::move(target));
                }
            }
        }
        emit_delta(chunk, false);
    } else if (type == "response.function_call_arguments.done") {
        auto& slot = tool_slots_[tool_slot(e)];
        auto done_args = str_or(e, "arguments");
        if (!done_args.empty()) slot.streamed_args = std::move(done_args);
        slot.item["arguments"] = slot.streamed_args;
        slot.item["status"] = "completed";
        slot.done = true;
    } else if (type == "response.output_item.done" && e.contains("item") &&
               e["item"].is_object()) {
        auto item = e.at("item");
        auto itype = str_or(item, "type");
        if (itype == "function_call") {
            size_t pos = tool_slot(e, item);
            auto& slot = tool_slots_[pos];
            auto cur_args = str_or(item, "arguments");
            if (cur_args.empty() && !slot.streamed_args.empty()) {
                item["arguments"] = slot.streamed_args;
            } else if (!cur_args.empty()) {
                slot.streamed_args = cur_args;
            }
            if (item.contains("arguments") && item["arguments"].is_null()) item["arguments"] = "";
            slot.item = std::move(item);
            slot.done = true;
            maybe_notify_tool_call_done(slot);
        } else if (itype == "reasoning") {
            auto rid = str_or(item, "id");
            bool replaced = false;
            if (!rid.empty()) {
                for (auto& existing : done_reasoning_) {
                    if (str_or(existing, "id") == rid) {
                        existing = item;
                        replaced = true;
                        break;
                    }
                }
            }
            if (!replaced) done_reasoning_.push_back(std::move(item));
        } else if (itype == "message") {
            const size_t pos = message_slot(e, item);
            auto& slot = message_slots_[pos];
            auto phase = str_or(item, "phase");
            if (!phase.empty()) slot.phase = std::move(phase);
            if (slot.phase == "commentary" && !slot.streamed_text.empty())
                emitted_commentary_to_output_ = true;
            std::string item_text;
            bool has_output_text = false;
            for (const auto& part : arr_or(item, "content")) {
                auto pt = str_or(part, "type");
                if (pt == "output_text") {
                    item_text += str_or(part, "text");
                    has_output_text = true;
                }
                if (pt == "refusal") stop_reason_ = "refusal";
            }
            if (has_output_text) {
                if (!item_text.starts_with(slot.streamed_text))
                    throw TransportError("final text conflicts with streamed output");
                const auto suffix = item_text.substr(slot.streamed_text.size());
                if (!suffix.empty()) {
                    emit_phase(StreamPhase::Responding);
                    emit_message_delta(pos, suffix);
                }
                slot.done_text = std::move(item_text);
                slot.has_done_text = true;
            }
            slot.done = true;
        }
    } else if (type == "response.completed") {
        responses(e.at("response"));
    } else if (type == "response.failed" || type == "response.incomplete") {
        const Json& response =
            (e.contains("response") && e["response"].is_object()) ? e.at("response") : e;
        if (type == "response.incomplete" &&
            str_or(obj_or(response, "incomplete_details"), "reason") == "max_output_tokens") {
            if (try_finish_incomplete_max_tokens(response)) return;
        }
        auto error = obj_or(response, "error");
        const auto retry_after = extract_retry_after_ms(error, response);
        for (const auto& candidate :
             {code_or(error, "code"), code_or(error, "type"), code_or(error, "status")}) {
            if (!candidate.empty() && is_retryable_stream_error(candidate))
                throw TransportError(type + ": " + candidate, retry_after);
        }
        const char* detail_key = type == "response.failed" ? "error" : "incomplete_details";
        Json detail = response.contains(detail_key) ? response.at(detail_key) : Json(nullptr);
        throw Error(type + ": " + clean_error(dump(detail)));
    } else if (e.contains("output")) {
        responses(e);
    }
}

} // namespace kilncode::protocol_detail
