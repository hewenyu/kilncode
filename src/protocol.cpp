#include "protocol.hpp"
#include <algorithm>
#include <map>
#include <set>

namespace kiln {
Json new_request(const Config& config, const Events& events) {
    constexpr size_t budget = 256 * 1024;
    size_t first = events.size(), bytes = 0, omit = 0;
    for (size_t i = events.size(); i-- > 1;) {
        const auto& event = events[i];
        const auto& type = event.at("type");
        if (type == "request" || type == "error" || type == "setup") continue;
        bytes += dump(event).size();
        if (bytes > budget && first != events.size()) break;
        if (bytes > budget && !omit && type == "tool") omit = i + 1;
        if (type == "user") first = i;
    }
    if (first == events.size()) throw Error("missing user message");
    return {{"type", "request"},
            {"model", config.model},
            {"protocol", config.protocol},
            {"read_only", config.permission == Permission::ReadOnly},
            {"from", first},
            {"omit_before", omit}};
}

Json request_body(const Events& events, size_t request_index) {
    size_t setup = request_index;
    while (setup > 0 && events.at(setup).at("type") != "setup")
        --setup;
    const auto& header = events.at(setup);
    const auto& req = events.at(request_index);
    const bool anthropic = req.at("protocol") == "anthropic";
    auto tools = Json::array();
    for (auto spec : header.at("tools")) {
        if (req.contains("available")) {
            const auto& names = req.at("available");
            if (std::find(names.begin(), names.end(), spec.at("name")) == names.end()) continue;
        } else if (req.at("read_only").get<bool>() && !spec.at("read_only").get<bool>())
            continue;
        spec.erase("read_only");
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
                if (failed) result = event.at("status").get<std::string>() + ": " + result;
                messages.push_back({{"type", "function_call_output"},
                                    {"call_id", event.at("call_id")},
                                    {"output", result}});
            }
        }
    }
    Json body{{"model", req.at("model")}, {"stream", true}, {"tools", tools}};
    body[anthropic ? "system" : "instructions"] =
        header.at("instructions").get<std::string>() + req.value("mode", "");
    body[anthropic ? "messages" : "input"] = std::move(messages);
    body[anthropic ? "max_tokens" : "max_output_tokens"] = 8192;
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
    Json done_items_ = Json::array();
    std::map<int, Json> blocks_;
    std::string stop_reason_;
    bool finished_ = false;

    void text(const std::string& chunk) {
        text_ += chunk;
        output_(chunk);
    }

    void usage(const Json& event) {
        if (!event.contains("usage") || !event["usage"].is_object()) return;
        for (const auto& key : {"input_tokens", "output_tokens"}) {
            const auto& data = event.at("usage");
            if (data.contains(key) && data[key].is_number_integer()) usage_[key] = data[key];
        }
    }

    void call(const Json& item, Json args) {
        auto name = item.at("name").get<std::string>();
        auto id = item.at(item.at("type") == "tool_use" ? "id" : "call_id").get<std::string>();
        if (name.empty() || id.empty() || !ids_.insert(id).second)
            throw Error("empty or duplicate tool call identifier");
        if (args.is_string()) {
            auto parsed = Json::parse(args.get<std::string>(), nullptr, false);
            if (!parsed.is_discarded()) args = std::move(parsed);
        }
        calls_.push_back({{"name", name}, {"id", id}, {"arguments", args}});
    }

    void responses(const Json& response) {
        if (response.value("status", "completed") != "completed")
            throw Error("API response did not complete");
        usage(response);
        const auto& items = response.contains("output") && !response.at("output").empty()
                                ? response.at("output")
                                : done_items_;
        std::string full;
        for (const auto& item : items) {
            if (item.at("type") == "function_call") {
                if (item.value("status", "completed") != "completed")
                    throw Error("incomplete tool call");
                call(item, item.at("arguments"));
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
        if (type == "error" || (e.contains("error") && !e["error"].is_null()))
            throw Error("API error: " + clip(dump(e.value("error", Json("unknown error"))), 500));
        if (finished_) return;
        if (anthropic) {
            anthropic_event(type, e);
        } else if (type == "response.output_text.delta") {
            text(e.at("delta").get<std::string>());
        } else if (type == "response.output_item.done") {
            done_items_.push_back(e.at("item"));
        } else if (type == "response.completed") {
            responses(e.at("response"));
        } else if (type == "response.failed" || type == "response.incomplete") {
            const auto& response = e.at("response");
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
            throw Error("incomplete API stream; no tools were executed");
        if (stop_reason_ == "max_tokens") throw Error("model reached its output limit");
        if (trim(text_).empty() && calls_.empty()) throw Error("empty assistant response");
        if (calls_.size() > 32) throw Error("too many tool calls in one model response");
        return {{"type", "assistant"}, {"text", text_}, {"calls", calls_}, {"usage", usage_}};
    }
};
}

Json complete(const Config& config, const Json& body, const TextSink& output) {
    Decoder decoder(output);
    post(config, body, [&](const Json& e) { decoder.receive(e, config.protocol == "anthropic"); });
    return decoder.finish();
}
}
