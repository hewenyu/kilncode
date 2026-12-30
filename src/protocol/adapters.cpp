#include "protocol/auth.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <set>

namespace kilncode {
namespace {
std::string str_or(const Json& obj, const char* key, const std::string& fallback = {}) {
    if (!obj.is_object()) return fallback;
    auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : fallback;
}
int64_t int_or(const Json& obj, const char* key, int64_t fallback = 0) {
    if (!obj.is_object()) return fallback;
    auto it = obj.find(key);
    return (it != obj.end() && it->is_number_integer()) ? it->get<int64_t>() : fallback;
}
Json obj_or(const Json& obj, const char* key) {
    if (!obj.is_object()) return Json::object();
    auto it = obj.find(key);
    return (it != obj.end() && it->is_object()) ? *it : Json::object();
}
Json arr_or(const Json& obj, const char* key) {
    if (!obj.is_object()) return Json::array();
    auto it = obj.find(key);
    return (it != obj.end() && it->is_array()) ? *it : Json::array();
}
} // namespace

Json request_body(const Events& events, size_t request_index) {
    size_t setup = request_index;
    while (setup > 0 && events.at(setup).at("type") != "setup")
        --setup;
    const auto& header = events.at(setup);
    const auto& req = events.at(request_index);
    const bool anthropic = req.at("protocol") == "anthropic";
    auto options = obj_or(req, "extra");
    if (req.contains("wire")) options.merge_patch(req.at("wire"));
    if (options.contains("min_output_tokens") && !options.at("min_output_tokens").is_number_integer())
        throw Error("invalid min_output_tokens");
    auto minimum = int_or(options, "min_output_tokens", 4096);
    if (minimum < 1 || minimum > 100000000) throw Error("invalid min_output_tokens");
    options.erase("min_output_tokens");
    if (anthropic && options.contains("thinking") && options["thinking"].is_object() &&
        str_or(options["thinking"], "type") != "enabled") {
        options["thinking"].erase("budget_tokens");
    }
    // An unspecified setting preserves provider defaults and permits same-profile replay.
    bool reasoning_active = false, reasoning_disabled = false;
    auto mode = options.find(anthropic ? "thinking" : "reasoning");
    if (mode != options.end() && mode->is_object()) {
        auto value = str_or(*mode, anthropic ? "type" : "effort");
        reasoning_disabled = value == (anthropic ? "disabled" : "none");
        reasoning_active = anthropic ? value == "enabled" || value == "adaptive"
                                     : !reasoning_disabled;
    }
    auto tools = Json::array();
    for (auto spec : header.at("tools")) {
        if (anthropic) {
            spec["input_schema"] = spec.at("parameters");
            spec.erase("parameters");
        } else {
            spec["type"] = "function";
            spec["strict"] = false;
        }
        tools.push_back(std::move(spec));
    }

    auto messages = Json::array();
    auto block = [&](const std::string& role, Json content) {
        if (messages.empty() || messages.back().at("role") != role)
            messages.push_back({{"role", role}, {"content", Json::array()}});
        messages.back()["content"].push_back(std::move(content));
    };
    for (size_t i = req.at("from").get<size_t>(); i < request_index; ++i) {
        const auto& event = events[i];
        auto type = event.at("type").get<std::string>();
        if (type == "user" || type == "assistant") {
            if (type == "assistant" && !reasoning_disabled && event.contains("provider_opaque")) {
                const auto origin = anthropic ? "anthropic_messages" : "openai_responses";
                if (str_or(event, "protocol_origin") == origin)
                    for (const auto& item : event.at("provider_opaque")) {
                        if (anthropic)
                            block("assistant", item);
                        else
                            messages.push_back(item);
                    }
            }
            auto text = event.at("text").get<std::string>();
            if (!trim(text).empty()) {
                if (anthropic)
                    block(type, {{"type", "text"}, {"text", text}});
                else
                    messages.push_back({{"role", type}, {"content", text}});
            }
            if (type == "user") continue;
            for (const auto& call : event.at("calls")) {
                auto args = call.at("arguments");
                if (anthropic) {
                    block("assistant",
                          {{"type", "tool_use"},
                           {"id", call.at("id")},
                           {"name", call.at("name")},
                           {"input", args.is_object() ? args : Json{{"_raw", args}}}});
                } else {
                    messages.push_back(
                        {{"type", "function_call"},
                         {"call_id", call.at("id")},
                         {"name", call.at("name")},
                         {"arguments", args.is_string() ? args.get<std::string>() : dump(args)}});
                }
            }
        } else if (type == "tool") {
            auto result = event.at("content").get<std::string>();
            bool failed = event.at("status") != "ok";
            if (anthropic) {
                block("user", {{"type", "tool_result"},
                               {"tool_use_id", event.at("call_id")},
                               {"content", result},
                               {"is_error", failed}});
            } else {
                if (failed) {
                    // Responses has no is_error field. Keep an executor report parseable
                    // even if only one member failed or the wave exceeded its slot limit.
                    auto object = Json::parse(result, nullptr, false);
                    if (object.is_object()) {
                        object["tool_status"] = event.at("status");
                        result = dump(object);
                    } else {
                        result = event.at("status").get<std::string>() + ": " + result;
                    }
                }
                messages.push_back({{"type", "function_call_output"},
                                    {"call_id", event.at("call_id")},
                                    {"output", result}});
            }
        }
    }
    if (anthropic && reasoning_active) {
        // Anthropic rejects thinking: enabled if any assistant tool_use after the last user text
        // lacks a thinking/redacted_thinking block (e.g. mid-turn cross-protocol switch).
        size_t last_user_text = 0;
        bool found_user = false;
        for (size_t i = messages.size(); i-- > 0;) {
            if (str_or(messages[i], "role") != "user") continue;
            bool has_text = false, has_tool_result = false;
            for (const auto& b : arr_or(messages[i], "content")) {
                auto bt = str_or(b, "type");
                if (bt == "text") has_text = true;
                if (bt == "tool_result") has_tool_result = true;
            }
            if (has_text && !has_tool_result) {
                last_user_text = i;
                found_user = true;
                break;
            }
        }
        bool missing_thinking = false;
        for (size_t i = found_user ? last_user_text + 1 : 0; i < messages.size(); ++i) {
            if (str_or(messages[i], "role") != "assistant") continue;
            bool has_tool = false, has_think = false;
            for (const auto& b : arr_or(messages[i], "content")) {
                auto bt = str_or(b, "type");
                if (bt == "tool_use") has_tool = true;
                if (bt == "thinking" || bt == "redacted_thinking") has_think = true;
            }
            if (has_tool && !has_think) {
                missing_thinking = true;
                break;
            }
        }
        if (missing_thinking) {
            reasoning_active = false;
            options.erase("thinking");
            options.erase("output_config");
        }
    }
    Json body{{"model", req.at("model")}, {"stream", true}};
    if (!tools.empty()) body["tools"] = tools;
    body[anthropic ? "system" : "instructions"] = header.at("instructions").get<std::string>();
    body[anthropic ? "messages" : "input"] = std::move(messages);
    auto max_key = anthropic ? "max_tokens" : "max_output_tokens";
    int64_t default_ceiling = reasoning_active ? 16384LL : 8192LL;
    if (req.contains("max_output_tokens") && req.at("max_output_tokens").is_number_integer()) {
        default_ceiling = req.at("max_output_tokens").get<int64_t>();
    }
    body[max_key] = default_ceiling;
    body.merge_patch(options);
    if (!body.contains(max_key) || !body.at(max_key).is_number_integer())
        body[max_key] = default_ceiling;
    if (anthropic && body.contains("thinking") && body["thinking"].is_object() &&
        str_or(body["thinking"], "type") != "enabled") {
        body["thinking"].erase("budget_tokens");
    }
    if (anthropic && reasoning_active) {
        body.erase("temperature");
        body.erase("top_p");
        body.erase("top_k");
        const auto& thinking = body.at("thinking");
        if (str_or(thinking, "type") == "enabled" && thinking.contains("budget_tokens") &&
            thinking["budget_tokens"].is_number_integer()) {
            int64_t budget = thinking.at("budget_tokens").get<int64_t>();
            if (budget < 1 || budget > 100000000) throw Error("invalid budget_tokens");
            body["max_tokens"] =
                std::max<int64_t>(int_or(body, "max_tokens", default_ceiling), budget + minimum);
        }
    }
    if (!anthropic && (reasoning_active || body.contains("include"))) {
        auto include = arr_or(body, "include");
        if (body.contains("include") && !body["include"].is_array())
            throw Error("include must be an array of strings");
        std::set<std::string> seen;
        body["include"] = Json::array();
        for (const auto& item : include) {
            if (!item.is_string()) throw Error("include must be an array of strings");
            if (seen.insert(item.get<std::string>()).second) body["include"].push_back(item);
        }
        if (reasoning_active && !seen.contains("reasoning.encrypted_content"))
            body["include"].push_back("reasoning.encrypted_content");
    }
    body["model"] = req.at("model");
    body["stream"] = true;
    if (!anthropic) body["store"] = false;
    return body;
}

namespace {
bool is_retryable_stream_error(std::string_view kind) {
    return kind == "overloaded_error" || kind == "rate_limit_error" || kind == "api_error" ||
           kind == "server_error" || kind == "rate_limit_exceeded" ||
           kind == "service_unavailable" || kind == "internal_error" || kind == "timeout";
}

std::string lower_ascii_str(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string redact_error_text(std::string text, const TransportOptions& config) {
    auto scrub_one = [&](std::string_view secret) {
        if (secret.size() < 4) return;
        text = redact(std::move(text), secret);
        auto enc = url_encode(secret);
        if (enc != secret && enc.size() >= 4) {
            text = redact(std::move(text), enc);
            auto low = lower_ascii_str(enc);
            if (low != enc) text = redact(std::move(text), low);
        }
        auto esc = dump(Json(std::string(secret)));
        if (esc.size() >= 6) {
            auto inner = std::string_view(esc).substr(1, esc.size() - 2);
            if (inner != secret) text = redact(std::move(text), inner);
        }
    };
    for (const auto& s : config.secret_values) scrub_one(s);
    if (!config.api_key.empty()) scrub_one(config.api_key);
    return text;
}

class Decoder {
    struct ToolSlot {
        std::optional<int64_t> output_index;
        std::string item_id;
        std::string call_id;
        Json item = Json::object();
        std::string streamed_args;
        bool done = false;
    };

    TextSink output_;
    std::function<std::string(std::string)> scrub_;
    std::string text_;
    Json calls_ = Json::array();
    std::set<std::string> ids_;
    Json usage_ = Json::object();
    // Preserve numeric output_index / insertion order across >=10 parallel tool calls.
    std::vector<ToolSlot> tool_slots_;
    std::map<int64_t, size_t> by_output_index_;
    std::map<std::string, size_t> by_item_id_;
    std::map<std::string, size_t> by_call_id_;
    std::vector<Json> done_reasoning_;
    Json opaque_ = Json::array();
    std::map<int, Json> blocks_;
    std::string stop_reason_;
    bool finished_ = false;

    std::string clean_error(std::string raw) const {
        if (scrub_) raw = scrub_(std::move(raw));
        return clip(raw, 500);
    }

    // All supplied identifiers must describe one slot. Only item events create
    // slots. An argument event without any identifier can target a sole slot.
    size_t tool_slot(const Json& e, const Json& item = nullptr) {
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

    void text(const std::string& chunk) {
        text_ += chunk;
        output_(chunk);
    }

    void usage(const Json& event) {
        if (!event.contains("usage") || !event["usage"].is_object()) return;
        const auto& data = event.at("usage");
        for (const auto& key : {"input_tokens", "output_tokens", "cache_read_input_tokens",
                                "cache_creation_input_tokens"}) {
            if (data.contains(key) && data[key].is_number_integer()) usage_[key] = data[key];
        }
        auto reasoning = obj_or(data, "output_tokens_details");
        if (reasoning.contains("reasoning_tokens") &&
            reasoning["reasoning_tokens"].is_number_integer())
            usage_["reasoning_tokens"] = reasoning["reasoning_tokens"];
        if (data.contains("reasoning_tokens") && data["reasoning_tokens"].is_number_integer())
            usage_["reasoning_tokens"] = data["reasoning_tokens"];
        auto details = obj_or(data, "input_tokens_details");
        if (details.contains("cached_tokens") && details["cached_tokens"].is_number_integer())
            usage_["cache_read_input_tokens"] = details["cached_tokens"];
    }

    void call(const Json& item, Json args) {
        auto name = str_or(item, "name");
        auto id = str_or(item, str_or(item, "type") == "tool_use" ? "id" : "call_id");
        if (name.empty() || id.empty() || !ids_.insert(id).second)
            throw Error("empty or duplicate tool call identifier");
        if (args.is_null()) {
            args = Json::object();
        } else if (args.is_string()) {
            auto raw = trim(args.get<std::string>());
            if (raw.empty()) {
                args = Json::object();
            } else {
                auto parsed = Json::parse(raw, nullptr, false);
                if (!parsed.is_discarded()) args = std::move(parsed);
            }
        }
        calls_.push_back({{"name", name}, {"id", id}, {"arguments", args}});
    }

    void responses(const Json& response) {
        if (str_or(response, "status", "completed") != "completed")
            throw Error("API response did not complete");
        usage(response);
        auto items = arr_or(response, "output");
        const size_t streamed = tool_slots_.size();
        std::vector<size_t> order;
        std::set<std::string> seen_call_ids;
        std::set<std::string> seen_reasoning_ids;
        bool had_output_reasoning = false, had_output_text = false;
        std::string full;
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
            } else if (itype == "message") {
                for (const auto& part : arr_or(item, "content")) {
                    auto pt = str_or(part, "type");
                    if (pt == "output_text") {
                        full += str_or(part, "text");
                        had_output_text = true;
                    }
                    if (pt == "refusal") stop_reason_ = "refusal";
                }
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
        if (had_output_text) {
            if (!full.starts_with(text_))
                throw TransportError("final text conflicts with streamed output");
            text(full.substr(text_.size()));
        }
        finished_ = true;
    }

    void anthropic_block(const Json& block) {
        auto bt = str_or(block, "type");
        if (bt == "text") text(str_or(block, "text"));
        if (bt == "thinking" || bt == "redacted_thinking") opaque_.push_back(block);
        if (bt == "tool_use")
            call(block, block.contains("input") && !block["input"].is_null() ? block.at("input")
                                                                             : Json::object());
    }

    void anthropic_event(const std::string& type, const Json& e) {
        if (type == "message") {
            usage(e);
            for (const auto& block : arr_or(e, "content"))
                anthropic_block(block);
            stop_reason_ = str_or(e, "stop_reason");
            finished_ = true;
        } else if (type == "message_start") {
            if (e.contains("message") && e["message"].is_object()) usage(e.at("message"));
        } else if (type == "content_block_start") {
            auto& block = blocks_[e.at("index").get<int>()] = e.at("content_block");
            if (str_or(block, "type") == "text") text(str_or(block, "text"));
        } else if (type == "content_block_delta") {
            const auto& delta = e.at("delta");
            auto it = blocks_.find(e.at("index").get<int>());
            if (it == blocks_.end())
                throw TransportError("malformed API event: unknown content block index");
            auto& block = it->second;
            auto dt = str_or(delta, "type");
            if (dt == "text_delta") text(str_or(delta, "text"));
            if (dt == "thinking_delta") {
                if (!block.contains("thinking") || !block["thinking"].is_string())
                    block["thinking"] = "";
                block["thinking"].get_ref<std::string&>() += str_or(delta, "thinking");
            }
            if (dt == "signature_delta") {
                if (!block.contains("signature") || !block["signature"].is_string())
                    block["signature"] = "";
                block["signature"].get_ref<std::string&>() += str_or(delta, "signature");
            }
            if (dt == "input_json_delta") {
                if (!block.contains("parts")) block["parts"] = "";
                block.at("parts").get_ref<std::string&>() += str_or(delta, "partial_json");
            }
        } else if (type == "content_block_stop") {
            int index = e.at("index").get<int>();
            auto it = blocks_.find(index);
            if (it == blocks_.end())
                throw TransportError("malformed API event: unknown content block index");
            const auto& block = it->second;
            auto bt = str_or(block, "type");
            if (bt == "tool_use") {
                Json args = block.contains("parts") && block["parts"].is_string() &&
                                    !block["parts"].get<std::string>().empty()
                                ? block.at("parts")
                                : (block.contains("input") && !block["input"].is_null()
                                       ? block.at("input")
                                       : Json::object());
                call(block, args);
            }
            if (bt == "thinking" || bt == "redacted_thinking") opaque_.push_back(block);
            blocks_.erase(it);
        } else if (type == "message_delta") {
            usage(e);
            if (e.contains("delta") && e["delta"].is_object()) {
                auto sr = str_or(e["delta"], "stop_reason");
                if (!sr.empty()) stop_reason_ = std::move(sr);
            }
        } else if (type == "message_stop") {
            finished_ = true;
        }
    }

  public:
    Decoder(TextSink output, std::function<std::string(std::string)> scrub)
        : output_(std::move(output)), scrub_(std::move(scrub)) {}

    void receive(const Json& e, bool anthropic, const std::string& sse_event = {}) {
        auto type = str_or(e, "type");
        const bool is_error_event =
            sse_event == "error" || type == "error" || (e.contains("error") && !e["error"].is_null());
        if (is_error_event) {
            const Json& err_obj =
                (e.contains("error") && e["error"].is_object()) ? e.at("error") : e;
            for (const auto& candidate :
                 {str_or(err_obj, "type"), str_or(err_obj, "code"), str_or(e, "code"),
                  (sse_event == "error" && type != "error") ? type : std::string{}}) {
                if (!candidate.empty() && is_retryable_stream_error(candidate))
                    throw TransportError("stream error: " + candidate);
            }
            const Json& detail =
                (e.contains("error") && !e["error"].is_null()) ? e.at("error") : e;
            throw Error("API error: " + clean_error(dump(detail)));
        }
        if (finished_) return;
        if (anthropic) {
            anthropic_event(type, e);
        } else if (type == "response.output_text.delta") {
            text(str_or(e, "delta"));
        } else if (type == "response.output_item.added" && e.contains("item") &&
                   str_or(e["item"], "type") == "function_call") {
            auto item = e.at("item");
            size_t pos = tool_slot(e, item);
            auto& slot = tool_slots_[pos];
            auto initial_args = str_or(item, "arguments");
            if (slot.streamed_args.empty() && !initial_args.empty())
                slot.streamed_args = initial_args;
            item["arguments"] = slot.streamed_args;
            slot.item = std::move(item);
        } else if (type == "response.function_call_arguments.delta") {
            auto& slot = tool_slots_[tool_slot(e)];
            slot.streamed_args += str_or(e, "delta");
            slot.item["arguments"] = slot.streamed_args;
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
                if (item.contains("arguments") && item["arguments"].is_null())
                    item["arguments"] = "";
                slot.item = std::move(item);
                slot.done = true;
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
            }
        } else if (type == "response.completed") {
            responses(e.at("response"));
        } else if (type == "response.failed" || type == "response.incomplete") {
            const auto& response = e.at("response");
            auto error = obj_or(response, "error");
            for (const auto& candidate : {str_or(error, "code"), str_or(error, "type")}) {
                if (!candidate.empty() && is_retryable_stream_error(candidate))
                    throw TransportError(type + ": " + candidate);
            }
            const char* detail_key = type == "response.failed" ? "error" : "incomplete_details";
            Json detail = response.contains(detail_key) ? response.at(detail_key) : Json(nullptr);
            throw Error(type + ": " + clean_error(dump(detail)));
        } else if (e.contains("output")) {
            responses(e);
        }
    }

    bool done() const { return finished_; }

    Json finish() {
        if (!finished_ || !blocks_.empty())
            throw TransportError("incomplete API stream; no tools were executed");
        if (stop_reason_ == "max_tokens") throw Error("model reached its output limit");
        if (stop_reason_ == "refusal") throw Error("model refused to respond");
        if (trim(text_).empty() && calls_.empty()) throw Error("empty assistant response");
        if (calls_.size() > 32) throw Error("too many tool calls in one model response");
        Json result = {
            {"type", "assistant"}, {"text", text_}, {"calls", calls_}, {"usage", usage_}};
        if (!opaque_.empty()) result["provider_opaque"] = std::move(opaque_);
        return result;
    }
};
}

Json complete(const TransportOptions& config, const Json& body, const TextSink& output) {
    Decoder decoder(output, [&](std::string text) { return redact_error_text(std::move(text), config); });
    post(
        config, body,
        [&](const Json& e, const std::string& sse_event) {
            try {
                decoder.receive(e, config.protocol == ProtocolKind::AnthropicMessages, sse_event);
            } catch (const Json::exception& err) {
                throw TransportError(std::string("malformed API event: ") + err.what());
            }
        },
        [&] { return decoder.done(); });
    return decoder.finish();
}
}
