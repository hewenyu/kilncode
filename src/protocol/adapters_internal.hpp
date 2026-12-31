#pragma once
#include "core/common.hpp"
#include "core/telemetry.hpp"
#include "protocol/protocol.hpp"
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace kilncode::protocol_detail {

std::string str_or(const Json& obj, const char* key, const std::string& fallback = {});
std::string code_or(const Json& obj, const char* key);
Json obj_or(const Json& obj, const char* key);
Json arr_or(const Json& obj, const char* key);
std::string lower_ascii_str(std::string_view s);
bool is_retryable_stream_error(std::string_view kind);
std::optional<int> extract_retry_after_ms(const Json& err_obj, const Json& root);
std::string redact_error_text(std::string text, const TransportOptions& config);
std::string_view tool_target_key(std::string_view name);
std::string peek_json_string_field(std::string_view partial_json, std::string_view key);

class Decoder {
    struct ToolSlot {
        std::optional<int64_t> output_index;
        std::string item_id;
        std::string call_id;
        Json item = Json::object();
        std::string streamed_args;
        bool done = false;
        bool target_emitted = false;
        bool prefetch_emitted = false;
    };

    struct MessageSlot {
        std::optional<int64_t> output_index;
        std::string item_id;
        std::string phase;
        std::map<int64_t, std::string> streamed_parts;
        std::map<int64_t, std::string> done_parts;
        std::string streamed_text;
        std::string done_text;
        bool has_done_text = false;
        bool done = false;
    };

    TextSink output_;
    std::function<std::string(std::string)> scrub_;
    ProgressSink progress_;
    ToolCallDoneSink on_tool_call_done_;
    StreamPhase current_phase_ = StreamPhase::Connecting;
    std::string current_tool_;
    std::string current_target_;
    bool phase_emitted_ = false;
    size_t ascii_rem_ = 0;
    int64_t reasoning_tokens_est_ = 0;
    bool has_reasoning_summary_ = false;
    bool summary_part_has_text_ = false;
    std::map<int64_t, std::string> summary_streamed_;
    std::string text_;
    std::string phase_;
    std::string commentary_;
    bool emitted_commentary_to_output_ = false;
    bool emitted_final_to_output_ = false;
    std::string last_output_tail_;
    Json calls_ = Json::array();
    std::set<std::string> ids_;
    Json usage_ = Json::object();
    // Preserve numeric output_index / insertion order across >=10 parallel tool calls.
    std::vector<ToolSlot> tool_slots_;
    std::map<int64_t, size_t> by_output_index_;
    std::map<std::string, size_t> by_item_id_;
    std::map<std::string, size_t> by_call_id_;
    std::vector<MessageSlot> message_slots_;
    std::map<int64_t, size_t> msg_by_output_index_;
    std::map<std::string, size_t> msg_by_item_id_;
    std::vector<Json> done_reasoning_;
    Json opaque_ = Json::array();
    std::map<int, Json> blocks_;
    std::set<int> target_emitted_blocks_;
    std::string stop_reason_;
    bool finished_ = false;

    std::string clean_error(std::string raw) const;
    size_t consume_delta_tokens(std::string_view chunk);
    void note_output_tail(std::string_view chunk);
    void emit_raw_output(std::string_view chunk);
    void emit_phase(StreamPhase phase, std::string tool = {}, std::string target = {});
    void emit_summary_break();
    void emit_delta(std::string_view chunk, bool visible,
                    std::string_view reasoning_summary = {});
    void emit_usage(bool anthropic);
    void text(const std::string& chunk);
    void usage(const Json& event);
    void call(const Json& item, Json args);
    void anthropic_block(const Json& block);
    void anthropic_event(const std::string& type, const Json& e);

    // Implemented in src/protocol/responses_decoder.cpp.
    size_t tool_slot(const Json& e, const Json& item = nullptr);
    void maybe_notify_tool_call_done(ToolSlot& slot);
    size_t message_slot(const Json& e, const Json& item = nullptr);
    size_t message_slot_for_delta(const Json& e);
    void emit_message_delta(size_t pos, const std::string& chunk);
    void reconcile_output_text_part(const Json& e, const std::string& full_part);
    void reconcile_summary_text(int64_t summary_index, const std::string& full_summary);
    bool reconcile_responses_messages(const Json& items, bool allow_refusal_abort);
    bool try_finish_incomplete_max_tokens(const Json& response);
    void responses(const Json& response);
    void responses_event(const std::string& type, const Json& e);

  public:
    Decoder(TextSink output, std::function<std::string(std::string)> scrub,
            ProgressSink progress = {}, ToolCallDoneSink on_tool_call_done = {});

    void receive(const Json& e, bool anthropic, const std::string& sse_event = {});
    bool done() const { return finished_; }
    Json finish();
};

} // namespace kilncode::protocol_detail
