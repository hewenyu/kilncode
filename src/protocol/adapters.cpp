#include "protocol/protocol.hpp"
#include <algorithm>
#include <map>
#include <set>

namespace kilncode {
Json request_body(const Events& events, size_t request_index) {
    size_t setup = request_index;
    while (setup > 0 && events.at(setup).at("type") != "setup")
        --setup;
    const auto& header = events.at(setup);
    const auto& req = events.at(request_index);
    const bool anthropic = req.at("protocol") == "anthropic";
    auto options = req.value("extra", Json::object());
    auto minimum = options.value("min_output_tokens", 4096);
    if (minimum < 1 || minimum > 100000000) throw Error("invalid min_output_tokens");
    options.erase("min_output_tokens");
    if (req.contains("wire")) options.merge_patch(req.at("wire"));
    // An unspecified setting preserves provider defaults and permits same-profile replay.
    bool reasoning_active = false, reasoning_disabled = false;
    auto mode = options.find(anthropic ? "thinking" : "reasoning");
    if (mode != options.end() && mode->is_object()) {
        auto value = mode->value(anthropic ? "type" : "effort", "");
        reasoning_disabled = value == (anthropic ? "disabled" : "none");
        reasoning_active = anthropic ? value == "enabled" || value == "adaptive"
                                     : !reasoning_disabled;
    }
    auto tools = Json::array();
    for (auto spec : header.at("tools")) {
        if (req.contains("available")) {
            const auto& names = req.at("available");
            if (std::find(names.begin(), names.end(), spec.at("name")) == names.end()) continue;
        }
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
                if (event.value("protocol_origin", "") == origin)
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
                    block("assistant", {{"type", "tool_use"},
                                        {"id", call.at("id")},
                                        {"name", call.at("name")},
                                        {"input", args.is_object() ? args : Json::object()}});
                } else {
                    messages.push_back({{"type", "function_call"},
                                        {"call_id", call.at("id")},
                                        {"name", call.at("name")},
                                        {"arguments", dump(args)}});
                }
            }
        } else if (type == "tool") {
            auto result = i < req.at("omit_before").get<size_t>()
                              ? std::string("[old tool output omitted]")
                              : event.at("content").get<std::string>();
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
    Json body{{"model", req.at("model")}, {"stream", true}};
    if (!tools.empty()) body["tools"] = tools;
    body[anthropic ? "system" : "instructions"] =
        header.at("instructions").get<std::string>() + req.value("mode", "");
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
    if (anthropic && reasoning_active) {
        body.erase("temperature");
        body.erase("top_p");
        body.erase("top_k");
        const auto& thinking = body.at("thinking");
        if (thinking.at("type") == "enabled" && thinking.contains("budget_tokens")) {
            int64_t budget = thinking.at("budget_tokens");
            if (budget < 1 || budget > 100000000) throw Error("invalid budget_tokens");
            body["max_tokens"] =
                std::max<int64_t>(body.value("max_tokens", default_ceiling), budget + minimum);
        }
    }
    if (!anthropic && (reasoning_active || body.contains("include"))) {
        auto include = body.value("include", Json::array());
        if (!include.is_array()) throw Error("include must be an array of strings");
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
class Decoder {
    TextSink output_;
    std::string text_;
    Json calls_ = Json::array();
    std::set<std::string> ids_;
    Json usage_ = Json::object();
    // Some compatible gateways omit completed.output and only emit indexed tool deltas.
    std::map<int, Json> tool_items_;
    std::map<int, Json> done_items_;
    Json opaque_ = Json::array();
    std::map<int, Json> blocks_;
    std::string stop_reason_;
    bool finished_ = false;

    void text(const std::string& chunk) {
        text_ += chunk;
        output_(chunk);
    }

    void usage(const Json& event) {
        if (!event.contains("usage") || !event["usage"].is_object()) return;
        for (const auto& key : {"input_tokens", "output_tokens", "cache_read_input_tokens",
                                "cache_creation_input_tokens"}) {
            const auto& data = event.at("usage");
            if (data.contains(key) && data[key].is_number_integer()) usage_[key] = data[key];
        }
        auto reasoning = event.at("usage").value("output_tokens_details", Json(nullptr));
        if (reasoning.is_object())
            usage_["reasoning_tokens"] = reasoning.value("reasoning_tokens", 0LL);
        if (event.at("usage").contains("reasoning_tokens") &&
            event.at("usage")["reasoning_tokens"].is_number_integer())
            usage_["reasoning_tokens"] = event.at("usage")["reasoning_tokens"];
        auto details = event.at("usage").value("input_tokens_details", Json(nullptr));
        if (details.is_object())
            usage_["cache_read_input_tokens"] = details.value("cached_tokens", 0);
    }

    void call(const Json& item, Json args) {
        auto name = item.at("name").get<std::string>();
        auto id = item.at(item.at("type") == "tool_use" ? "id" : "call_id").get<std::string>();
        if (name.empty() || id.empty() || !ids_.insert(id).second)
            throw Error("empty or duplicate tool call identifier");
        if (args.is_string()) {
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
        if (response.value("status", "completed") != "completed")
            throw Error("API response did not complete");
        usage(response);
        auto items = response.value("output", Json::array());
        if (items.empty()) {
            for (const auto& [index, item] : tool_items_)
                if (!done_items_.contains(index))
                    throw TransportError("incomplete function arguments");
            for (const auto& [index, item] : done_items_)
                items.push_back(item);
        }
        std::string full;
        for (const auto& item : items) {
            if (item.at("type") == "function_call") {
                if (item.value("status", "completed") != "completed")
                    throw Error("incomplete tool call");
                call(item, item.at("arguments"));
            } else if (item.at("type") == "reasoning") {
                opaque_.push_back(item);
            } else if (item.at("type") == "message") {
                for (const auto& part : item.at("content")) {
                    if (part.at("type") == "output_text")
                        full += part.at("text").get<std::string>();
                    if (part.at("type") == "refusal") full += part.at("refusal").get<std::string>();
                }
            }
        }
        if (!full.empty() && full.starts_with(text_)) text(full.substr(text_.size()));
        finished_ = true;
    }

    void anthropic_block(const Json& block) {
        if (block.at("type") == "text") text(block.at("text").get<std::string>());
        if (block.at("type") == "thinking" || block.at("type") == "redacted_thinking")
            opaque_.push_back(block);
        if (block.at("type") == "tool_use") call(block, block.at("input"));
    }

    void anthropic_event(const std::string& type, const Json& e) {
        if (type == "message") {
            usage(e);
            for (const auto& block : e.at("content"))
                anthropic_block(block);
            stop_reason_ = e.value("stop_reason", "");
            finished_ = true;
        } else if (type == "message_start") {
            usage(e.at("message"));
        } else if (type == "content_block_start") {
            auto& block = blocks_[e.at("index").get<int>()] = e.at("content_block");
            if (block.at("type") == "text") text(block.value("text", ""));
        } else if (type == "content_block_delta") {
            const auto& delta = e.at("delta");
            auto& block = blocks_.at(e.at("index").get<int>());
            if (delta.at("type") == "text_delta") text(delta.at("text").get<std::string>());
            if (delta.at("type") == "thinking_delta") {
                if (!block.contains("thinking") || !block["thinking"].is_string())
                    block["thinking"] = "";
                block["thinking"].get_ref<std::string&>() += delta.value("thinking", "");
            }
            if (delta.at("type") == "signature_delta") {
                if (!block.contains("signature") || !block["signature"].is_string())
                    block["signature"] = "";
                block["signature"].get_ref<std::string&>() += delta.value("signature", "");
            }
            if (delta.at("type") == "input_json_delta") {
                if (!block.contains("parts")) block["parts"] = "";
                block.at("parts").get_ref<std::string&>() +=
                    delta.at("partial_json").get<std::string>();
            }
        } else if (type == "content_block_stop") {
            int index = e.at("index");
            const auto& block = blocks_.at(index);
            if (block.at("type") == "tool_use") {
                const auto& args = block.contains("parts") && block.at("parts") != ""
                                       ? block.at("parts")
                                       : block.at("input");
                call(block, args);
            }
            if (block.at("type") == "thinking" || block.at("type") == "redacted_thinking")
                opaque_.push_back(block);
            blocks_.erase(index);
        } else if (type == "message_delta") {
            usage(e);
            if (e.at("delta").contains("stop_reason") &&
                e.at("delta").at("stop_reason").is_string())
                stop_reason_ = e.at("delta").at("stop_reason").get<std::string>();
        } else if (type == "message_stop") {
            finished_ = true;
        }
    }

  public:
    explicit Decoder(TextSink output) : output_(std::move(output)) {}

    void receive(const Json& e, bool anthropic) {
        auto type = e.value("type", "");
        if (type == "error" && e.contains("error") && e["error"].is_object()) {
            auto kind = e["error"].value("type", "");
            if (kind == "overloaded_error" || kind == "rate_limit_error" || kind == "api_error")
                throw TransportError("stream error: " + kind);
        }
        if (type == "error" || (e.contains("error") && !e["error"].is_null()))
            throw Error("API error: " + clip(dump(e.value("error", Json("unknown error"))), 500));
        if (finished_) return;
        if (anthropic) {
            anthropic_event(type, e);
        } else if (type == "response.output_text.delta") {
            text(e.at("delta").get<std::string>());
        } else if (type == "response.output_item.added" &&
                   e.at("item").at("type") == "function_call") {
            auto& item = tool_items_[e.value("output_index", 0)] = e.at("item");
            item["arguments"] = item.value("arguments", "");
        } else if (type == "response.function_call_arguments.delta") {
            auto it = tool_items_.find(e.value("output_index", 0));
            if (it != tool_items_.end())
                it->second.at("arguments").get_ref<std::string&>() += e.value("delta", "");
        } else if (type == "response.function_call_arguments.done") {
            int i = e.value("output_index", 0);
            if (auto it = tool_items_.find(i); it != tool_items_.end()) {
                auto item = it->second;
                if (e.contains("arguments")) item["arguments"] = e.at("arguments");
                item["status"] = "completed";
                done_items_[i] = std::move(item);
            }
        } else if (type == "response.output_item.done") {
            done_items_[e.value("output_index", static_cast<int>(done_items_.size()))] =
                e.at("item");
        } else if (type == "response.completed") {
            responses(e.at("response"));
        } else if (type == "response.failed" || type == "response.incomplete") {
            const auto& response = e.at("response");
            auto error = response.value("error", Json(nullptr));
            if (error.is_object()) {
                auto code = error.value("code", "");
                if (code == "rate_limit_exceeded" || code == "server_error" ||
                    code == "service_unavailable")
                    throw TransportError(type + ": " + code);
            }
            throw Error(
                type + ": " +
                clip(dump(response.value(type == "response.failed" ? "error" : "incomplete_details",
                                         Json(nullptr))),
                     500));
        } else if (e.contains("output")) {
            responses(e);
        }
    }

    Json finish() {
        if (!finished_ || !blocks_.empty())
            throw TransportError("incomplete API stream; no tools were executed");
        if (stop_reason_ == "max_tokens") throw Error("model reached its output limit");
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
    Decoder decoder(output);
    post(config, body, [&](const Json& e) {
        try {
            decoder.receive(e, config.protocol == ProtocolKind::AnthropicMessages);
        } catch (const Json::exception& err) {
            throw TransportError(std::string("malformed API event: ") + err.what());
        }
    });
    return decoder.finish();
}
}
