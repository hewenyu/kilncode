#include "core/types.hpp"
#include "protocol/auth.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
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
Json responses_message(const std::string& role, const std::string& text,
                       const std::string& id = {}, const std::string& phase = {}) {
    const char* text_type = role == "assistant" ? "output_text" : "input_text";
    Json msg = {{"type", "message"},
                {"role", role},
                {"content", Json::array({{{"type", text_type}, {"text", text}}})}};
    if (!id.empty()) msg["id"] = id;
    if (!phase.empty()) msg["phase"] = phase;
    return msg;
}
} // namespace

Json request_body(const RequestInput& req) {
    const bool anthropic = req.protocol == "anthropic";
    auto options = req.extra.is_object() ? req.extra : Json::object();
    if (req.wire.is_object()) options.merge_patch(req.wire);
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
    if (req.tools.is_array()) {
        for (auto spec : req.tools) {
            if (anthropic) {
                spec["input_schema"] = spec.at("parameters");
                spec.erase("parameters");
            } else {
                spec["type"] = "function";
                spec["strict"] = false;
            }
            tools.push_back(std::move(spec));
        }
    }

    const std::string& base =
        !req.base_instructions.empty() ? req.base_instructions : req.instructions;

    auto messages = Json::array();
    auto block = [&](const std::string& role, Json content) {
        if (messages.empty() || messages.back().at("role") != role)
            messages.push_back({{"role", role}, {"content", Json::array()}});
        messages.back()["content"].push_back(std::move(content));
    };

    if (!anthropic) {
        // Exact Codex ResponseItem prefix order (input[0..2]); never emit top-level "instructions".
        if (!base.empty())
            messages.push_back(responses_message("developer", base, "msg_" + sha256(base).substr(0, 24)));
        if (!req.developer_policy.empty())
            messages.push_back(responses_message("developer", req.developer_policy));
        if (!req.user_context.empty())
            messages.push_back(responses_message("user", req.user_context));
    } else if (!trim(req.user_context).empty()) {
        block("user", {{"type", "text"}, {"text", req.user_context}});
    }

    for (const auto& event : req.items) {
        auto type = event.at("type").get<std::string>();
        if (type == "context_delta") {
            auto text = str_or(event, "text");
            if (trim(text).empty()) continue;
            if (anthropic) {
                block("user", {{"type", "text"}, {"text", text}});
            } else {
                auto role = str_or(event, "role", "user");
                messages.push_back(
                    responses_message(role == "developer" ? "developer" : "user", text));
            }
        } else if (type == "user" || type == "assistant") {
            if (type == "assistant" && !reasoning_disabled && event.contains("provider_opaque")) {
                const auto origin = anthropic ? "anthropic_messages" : "openai_responses";
                if (str_or(event, "protocol_origin") == origin) {
                    for (const auto& item : event.at("provider_opaque")) {
                        if (anthropic)
                            block("assistant", item);
                        else
                            messages.push_back(item);
                    }
                }
            }
            if (type == "assistant" && !anthropic) {
                auto commentary = str_or(event, "commentary");
                if (!trim(commentary).empty()) {
                    messages.push_back(
                        responses_message("assistant", commentary, {}, "commentary"));
                }
            }
            auto text = str_or(event, "text");
            if (!trim(text).empty()) {
                if (anthropic) {
                    block(type, {{"type", "text"}, {"text", text}});
                } else {
                    messages.push_back(responses_message(
                        type, text, {}, type == "assistant" ? str_or(event, "phase") : std::string{}));
                }
            }
            if (type == "user") continue;
            for (const auto& call : arr_or(event, "calls")) {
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

    Json body{{"model", req.model}, {"stream", true}};
    if (!tools.empty()) {
        body["tools"] = tools;
        if (!anthropic) {
            body["tool_choice"] = "auto";
            body["parallel_tool_calls"] = true;
        }
    }
    if (!anthropic) {
        if (!req.prompt_cache_key.empty()) body["prompt_cache_key"] = req.prompt_cache_key;
    } else {
        Json system_blocks = Json::array();
        if (!base.empty()) {
            system_blocks.push_back(
                {{"type", "text"}, {"text", base}, {"cache_control", {{"type", "ephemeral"}}}});
        }
        if (!req.developer_policy.empty()) {
            system_blocks.push_back({{"type", "text"},
                                     {"text", req.developer_policy},
                                     {"cache_control", {{"type", "ephemeral"}}}});
        }
        if (!system_blocks.empty()) body["system"] = std::move(system_blocks);
    }
    body[anthropic ? "messages" : "input"] = std::move(messages);

    auto max_key = anthropic ? "max_tokens" : "max_output_tokens";
    int64_t default_ceiling = reasoning_active ? 16384LL : 8192LL;
    if (req.max_output_tokens) default_ceiling = *req.max_output_tokens;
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
    body["model"] = req.model;
    body["stream"] = true;
    if (!anthropic) body["store"] = false;
    return body;
}

Json request_body(const Events& events, size_t request_index) {
    size_t setup = request_index;
    while (setup > 0 && events.at(setup).at("type") != "setup")
        --setup;
    const auto& header = events.at(setup);
    const auto& req_ev = events.at(request_index);
    RequestInput req;
    req.base_instructions = str_or(header, "base_instructions");
    req.developer_policy = str_or(header, "developer_policy");
    req.user_context = str_or(header, "user_context");
    req.instructions = str_or(header, "instructions");
    req.tools = arr_or(header, "tools");
    req.protocol = str_or(req_ev, "protocol", "responses");
    req.model = req_ev.at("model").get<std::string>();
    req.extra = obj_or(req_ev, "extra");
    req.wire = obj_or(req_ev, "wire");
    req.prompt_cache_key = str_or(req_ev, "prompt_cache_key");
    if (req_ev.contains("max_output_tokens") && req_ev.at("max_output_tokens").is_number_integer())
        req.max_output_tokens = req_ev.at("max_output_tokens").get<int64_t>();
    for (size_t i = req_ev.at("from").get<size_t>(); i < request_index; ++i)
        req.items.push_back(events[i]);
    return request_body(req);
}
} // namespace kilncode
