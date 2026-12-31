#include "protocol/adapters_internal.hpp"
#include "protocol/auth.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

namespace kilncode {
namespace protocol_detail {
namespace {
std::optional<double> nonneg_number(const Json& val) {
    if (val.is_number()) {
        double d = val.get<double>();
        if (std::isfinite(d) && d >= 0.0) return d;
        return std::nullopt;
    }
    if (val.is_string()) {
        auto sv = trim(val.get<std::string>());
        if (sv.empty() || sv.size() > 32) return std::nullopt;
        char* end = nullptr;
        double d = std::strtod(sv.c_str(), &end);
        if (end && *end == '\0' && std::isfinite(d) && d >= 0.0) return d;
    }
    return std::nullopt;
}

std::optional<int> extract_retry_after_from(const Json& obj) {
    if (!obj.is_object()) return std::nullopt;
    for (const char* key : {"retry_after_ms", "reset_ms"}) {
        if (auto it = obj.find(key); it != obj.end()) {
            if (auto v = nonneg_number(*it))
                return static_cast<int>(std::clamp(std::ceil(*v), 0.0, 300000.0));
        }
    }
    for (const char* key : {"retry_after", "retry_after_seconds"}) {
        if (auto it = obj.find(key); it != obj.end()) {
            if (auto v = nonneg_number(*it))
                return static_cast<int>(std::clamp(std::ceil(*v * 1000.0), 0.0, 300000.0));
        }
    }
    return std::nullopt;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7f) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7ff) {
        out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp <= 0xffff) {
        out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp <= 0x10ffff) {
        out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool parse_hex4(std::string_view s, size_t pos, uint32_t& out) {
    if (pos + 4 > s.size()) return false;
    uint32_t val = 0;
    for (size_t i = 0; i < 4; ++i) {
        int d = hex_digit(s[pos + i]);
        if (d < 0) return false;
        val = (val << 4) | static_cast<uint32_t>(d);
    }
    out = val;
    return true;
}

// Reads a JSON string starting immediately after the opening quote.
// When max_bytes > 0, succeeds once the closing quote or ~max_bytes UTF-8 bytes are reached.
bool read_json_string(std::string_view s, size_t& pos, std::string* out, size_t max_bytes = 0) {
    while (pos < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[pos]);
        if (c == '"') {
            ++pos;
            return true;
        }
        if (c == '\\') {
            if (pos + 1 >= s.size()) return false;
            char esc = s[pos + 1];
            pos += 2;
            std::string decoded;
            switch (esc) {
            case '"': decoded = "\""; break;
            case '\\': decoded = "\\"; break;
            case '/': decoded = "/"; break;
            case 'b': decoded = "\b"; break;
            case 'f': decoded = "\f"; break;
            case 'n': decoded = "\n"; break;
            case 'r': decoded = "\r"; break;
            case 't': decoded = "\t"; break;
            case 'u': {
                uint32_t cp = 0;
                if (!parse_hex4(s, pos, cp)) return false;
                pos += 4;
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    if (pos + 6 > s.size() || s[pos] != '\\' || s[pos + 1] != 'u') return false;
                    uint32_t low = 0;
                    if (!parse_hex4(s, pos + 2, low)) return false;
                    pos += 6;
                    if (low >= 0xdc00 && low <= 0xdfff)
                        cp = 0x10000 + (((cp - 0xd800) << 10) | (low - 0xdc00));
                    else
                        cp = '?';
                } else if (cp >= 0xdc00 && cp <= 0xdfff) {
                    cp = '?';
                }
                if (out) append_utf8(decoded, cp);
                break;
            }
            default: decoded.push_back(esc); break;
            }
            if (out) {
                if (max_bytes && out->size() + decoded.size() > max_bytes && !out->empty())
                    return true;
                *out += decoded;
                if (max_bytes && out->size() >= max_bytes) return true;
            }
            continue;
        }
        size_t next = pos + 1;
        if (c >= 0x80) {
            while (next < s.size() && (static_cast<unsigned char>(s[next]) & 0xc0) == 0x80)
                ++next;
            if (next == s.size()) {
                size_t expected = (c >= 0xf0) ? 4 : (c >= 0xe0) ? 3 : (c >= 0xc0) ? 2 : 1;
                if (next - pos < expected) return false;
            }
        }
        if (out) {
            size_t len = next - pos;
            if (max_bytes && out->size() + len > max_bytes && !out->empty()) return true;
            out->append(s.data() + pos, len);
            if (max_bytes && out->size() >= max_bytes) return true;
        }
        pos = next;
    }
    return false;
}

bool skip_json_ws(std::string_view s, size_t& pos) {
    while (pos < s.size() &&
           (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n'))
        ++pos;
    return pos < s.size();
}

bool skip_json_value(std::string_view s, size_t& pos) {
    if (!skip_json_ws(s, pos)) return false;
    char c = s[pos];
    if (c == '"') {
        ++pos;
        return read_json_string(s, pos, nullptr, 0);
    }
    if (c == '{' || c == '[') {
        int depth = 1;
        ++pos;
        while (pos < s.size() && depth > 0) {
            char ch = s[pos++];
            if (ch == '"') {
                if (!read_json_string(s, pos, nullptr, 0)) return false;
            } else if (ch == '{' || ch == '[') {
                ++depth;
            } else if (ch == '}' || ch == ']') {
                --depth;
            }
        }
        return depth == 0;
    }
    while (pos < s.size()) {
        char ch = s[pos];
        if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\r' ||
            ch == '\n')
            return true;
        ++pos;
    }
    return false;
}
} // namespace

std::string str_or(const Json& obj, const char* key, const std::string& fallback) {
    if (!obj.is_object()) return fallback;
    auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : fallback;
}

std::string code_or(const Json& obj, const char* key) {
    if (!obj.is_object()) return {};
    auto it = obj.find(key);
    if (it == obj.end()) return {};
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number_integer()) return std::to_string(it->get<int64_t>());
    return {};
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

std::string lower_ascii_str(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool is_retryable_stream_error(std::string_view kind) {
    const auto k = lower_ascii_str(kind);
    return k == "overloaded_error" || k == "rate_limit_error" || k == "api_error" ||
           k == "server_error" || k == "rate_limit_exceeded" || k == "service_unavailable" ||
           k == "internal_error" || k == "timeout" || k == "too_many_requests" ||
           k == "rate_limit" || k == "tokens_limit_exceeded" ||
           k == "concurrency_limit_exceeded" || k == "capacity_exceeded" ||
           k == "model_overloaded" || k == "slow_down" || k == "throttling_error" || k == "429" ||
           k == "500" || k == "502" || k == "503" || k == "504" || k == "529";
}

std::optional<int> extract_retry_after_ms(const Json& err_obj, const Json& root) {
    if (auto v = extract_retry_after_from(err_obj)) return v;
    if (auto v = extract_retry_after_from(obj_or(err_obj, "details"))) return v;
    if (auto v = extract_retry_after_from(obj_or(err_obj, "metadata"))) return v;
    return extract_retry_after_from(root);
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

std::string_view tool_target_key(std::string_view name) {
    if (name == "read_file" || name == "edit_file") return "path";
    if (name == "shell") return "command";
    if (name == "exec_command") return "cmd";
    if (name == "search_files") return "pattern";
    return {};
}

std::string peek_json_string_field(std::string_view partial_json, std::string_view key) {
    size_t pos = 0;
    if (!skip_json_ws(partial_json, pos) || partial_json[pos] != '{') return {};
    ++pos;
    bool first = true;
    while (skip_json_ws(partial_json, pos)) {
        if (partial_json[pos] == '}') return {};
        if (!first) {
            if (partial_json[pos] != ',') return {};
            ++pos;
            if (!skip_json_ws(partial_json, pos)) return {};
        }
        first = false;
        if (partial_json[pos] != '"') return {};
        ++pos;
        std::string field;
        if (!read_json_string(partial_json, pos, &field, 0)) return {};
        if (!skip_json_ws(partial_json, pos) || partial_json[pos] != ':') return {};
        ++pos;
        if (!skip_json_ws(partial_json, pos)) return {};
        if (field == key) {
            if (partial_json[pos] != '"') return {};
            ++pos;
            std::string value;
            if (!read_json_string(partial_json, pos, &value, 64)) return {};
            return value;
        }
        if (!skip_json_value(partial_json, pos)) return {};
    }
    return {};
}

Decoder::Decoder(TextSink output, std::function<std::string(std::string)> scrub,
                 ProgressSink progress, ToolCallDoneSink on_tool_call_done)
    : output_(std::move(output)), scrub_(std::move(scrub)), progress_(std::move(progress)),
      on_tool_call_done_(std::move(on_tool_call_done)) {}

std::string Decoder::clean_error(std::string raw) const {
    if (scrub_) raw = scrub_(std::move(raw));
    return clip(raw, 500);
}

size_t Decoder::consume_delta_tokens(std::string_view chunk) {
    size_t wide = 0;
    for (unsigned char c : chunk) {
        if (c < 128)
            ++ascii_rem_;
        else if ((c & 0xc0) != 0x80)
            ++wide;
    }
    const size_t ascii_toks = ascii_rem_ / 4;
    ascii_rem_ %= 4;
    return ascii_toks + wide;
}

void Decoder::note_output_tail(std::string_view chunk) {
    if (chunk.empty()) return;
    if (chunk.size() >= 2) {
        last_output_tail_.assign(chunk.data() + chunk.size() - 2, 2);
    } else {
        if (last_output_tail_.size() == 2) last_output_tail_.erase(0, 1);
        last_output_tail_.push_back(chunk[0]);
    }
}

void Decoder::emit_raw_output(std::string_view chunk) {
    if (chunk.empty()) return;
    note_output_tail(chunk);
    output_(chunk);
}

void Decoder::emit_phase(StreamPhase phase, std::string tool, std::string target) {
    if (!progress_) return;
    if (phase_emitted_ && phase == current_phase_ && tool == current_tool_ &&
        target == current_target_)
        return;
    current_phase_ = phase;
    current_tool_ = std::move(tool);
    current_target_ = std::move(target);
    phase_emitted_ = true;
    StreamProgress ev;
    ev.kind = StreamProgress::Kind::Phase;
    ev.phase = current_phase_;
    ev.tool_name = current_tool_;
    ev.tool_target = current_target_;
    ev.reasoning_tokens = reasoning_tokens_est_;
    progress_(ev);
}

void Decoder::emit_summary_break() {
    emit_phase(StreamPhase::Thinking);
    if (!progress_) return;
    StreamProgress ev;
    ev.kind = StreamProgress::Kind::Phase;
    ev.phase = StreamPhase::Thinking;
    ev.tool_name = current_tool_;
    ev.tool_target = current_target_;
    ev.reasoning_tokens = reasoning_tokens_est_;
    ev.reasoning_summary_break = true;
    if (has_reasoning_summary_ && summary_part_has_text_) {
        ev.reasoning_summary = "\n\n";
        summary_part_has_text_ = false;
    }
    progress_(ev);
}

void Decoder::emit_delta(std::string_view chunk, bool visible,
                         std::string_view reasoning_summary) {
    if (!progress_ || chunk.empty()) return;
    StreamProgress ev;
    ev.kind = StreamProgress::Kind::Delta;
    ev.phase = current_phase_;
    ev.tool_name = current_tool_;
    ev.tool_target = current_target_;
    if (!reasoning_summary.empty()) ev.reasoning_summary = std::string(reasoning_summary);
    ev.reasoning_tokens = reasoning_tokens_est_;
    ev.delta_bytes = chunk.size();
    ev.delta_tokens_est = consume_delta_tokens(chunk);
    ev.is_visible_text = visible;
    progress_(ev);
}

void Decoder::emit_usage(bool anthropic) {
    if (!progress_ || usage_.empty()) return;
    StreamProgress ev;
    ev.kind = StreamProgress::Kind::Usage;
    ev.phase = current_phase_;
    ev.tool_name = current_tool_;
    ev.tool_target = current_target_;
    auto get_opt = [&](const char* key) -> int64_t {
        if (!usage_.contains(key) || !usage_.at(key).is_number_integer()) return -1;
        return std::max<int64_t>(0, usage_.at(key).get<int64_t>());
    };
    const int64_t raw_in = get_opt("input_tokens");
    const int64_t out = get_opt("output_tokens");
    const int64_t cached = get_opt("cache_read_input_tokens");
    const int64_t cache_create = get_opt("cache_creation_input_tokens");
    const int64_t reasoning = get_opt("reasoning_tokens");
    if (raw_in >= 0) {
        int64_t total_in = raw_in;
        if (anthropic) {
            if (cached > 0) total_in += cached;
            if (cache_create > 0) total_in += cache_create;
        }
        ev.input_tokens = total_in;
    }
    ev.output_tokens = out;
    ev.cached_tokens = cached;
    ev.cache_creation_tokens = cache_create;
    ev.reasoning_tokens = reasoning >= 0 ? reasoning : reasoning_tokens_est_;
    progress_(ev);
}

void Decoder::text(const std::string& chunk) {
    if (chunk.empty()) return;
    text_ += chunk;
    emit_raw_output(chunk);
    emit_delta(chunk, true);
}

void Decoder::usage(const Json& event) {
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

void Decoder::call(const Json& item, Json args) {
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

void Decoder::anthropic_block(const Json& block) {
    auto bt = str_or(block, "type");
    if (bt == "text") text(str_or(block, "text"));
    if (bt == "thinking" || bt == "redacted_thinking") opaque_.push_back(block);
    if (bt == "tool_use")
        call(block, block.contains("input") && !block["input"].is_null() ? block.at("input")
                                                                         : Json::object());
}

void Decoder::anthropic_event(const std::string& type, const Json& e) {
    if (type == "message") {
        usage(e);
        emit_usage(true);
        for (const auto& block : arr_or(e, "content")) anthropic_block(block);
        stop_reason_ = str_or(e, "stop_reason");
        finished_ = true;
    } else if (type == "message_start") {
        if (e.contains("message") && e["message"].is_object()) {
            usage(e.at("message"));
            emit_usage(true);
        }
    } else if (type == "content_block_start") {
        int index = e.at("index").get<int>();
        target_emitted_blocks_.erase(index);
        auto& block = blocks_[index] = e.at("content_block");
        auto bt = str_or(block, "type");
        if (bt == "thinking" || bt == "redacted_thinking") {
            emit_phase(StreamPhase::Thinking);
        } else if (bt == "text") {
            emit_phase(StreamPhase::Responding);
            text(str_or(block, "text"));
        } else if (bt == "tool_use") {
            emit_phase(StreamPhase::PreparingTool, str_or(block, "name"));
        }
    } else if (type == "content_block_delta") {
        const auto& delta = e.at("delta");
        int index = e.at("index").get<int>();
        auto it = blocks_.find(index);
        if (it == blocks_.end())
            throw TransportError("malformed API event: unknown content block index");
        auto& block = it->second;
        auto dt = str_or(delta, "type");
        if (dt == "text_delta") {
            emit_phase(StreamPhase::Responding);
            text(str_or(delta, "text"));
        }
        if (dt == "thinking_delta") {
            emit_phase(StreamPhase::Thinking);
            auto chunk = str_or(delta, "thinking");
            if (!block.contains("thinking") || !block["thinking"].is_string())
                block["thinking"] = "";
            block["thinking"].get_ref<std::string&>() += chunk;
            if (!chunk.empty()) reasoning_tokens_est_ += static_cast<int64_t>((chunk.size() + 3) / 4);
            emit_delta(chunk, false);
        }
        if (dt == "signature_delta") {
            if (!block.contains("signature") || !block["signature"].is_string())
                block["signature"] = "";
            block["signature"].get_ref<std::string&>() += str_or(delta, "signature");
        }
        if (dt == "input_json_delta") {
            auto chunk = str_or(delta, "partial_json");
            if (!block.contains("parts")) block["parts"] = "";
            auto& parts = block.at("parts").get_ref<std::string&>();
            parts += chunk;
            if (!chunk.empty() && !target_emitted_blocks_.contains(index) &&
                parts.size() <= 16384) {
                auto name = str_or(block, "name");
                if (auto key = tool_target_key(name); !key.empty()) {
                    auto target = peek_json_string_field(parts, key);
                    if (!target.empty()) {
                        target_emitted_blocks_.insert(index);
                        emit_phase(StreamPhase::PreparingTool, name, std::move(target));
                    }
                }
            }
            emit_delta(chunk, false);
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
            if (on_tool_call_done_ && !calls_.empty() && calls_.back().at("arguments").is_object())
                on_tool_call_done_(calls_.back());
        }
        if (bt == "thinking" || bt == "redacted_thinking") opaque_.push_back(block);
        target_emitted_blocks_.erase(index);
        blocks_.erase(it);
    } else if (type == "message_delta") {
        usage(e);
        emit_usage(true);
        if (e.contains("delta") && e["delta"].is_object()) {
            auto sr = str_or(e["delta"], "stop_reason");
            if (!sr.empty()) stop_reason_ = std::move(sr);
        }
    } else if (type == "message_stop") {
        finished_ = true;
    }
}

void Decoder::receive(const Json& e, bool anthropic, const std::string& sse_event) {
    auto type = str_or(e, "type");
    const bool is_error_event =
        sse_event == "error" || type == "error" || (e.contains("error") && !e["error"].is_null());
    if (is_error_event) {
        const Json& err_obj =
            (e.contains("error") && e["error"].is_object()) ? e.at("error") : e;
        const auto retry_after = extract_retry_after_ms(err_obj, e);
        for (const auto& candidate :
             {code_or(err_obj, "type"), code_or(err_obj, "code"), code_or(err_obj, "status"),
              code_or(e, "code"), code_or(e, "status"),
              (sse_event == "error" && type != "error") ? type : std::string{}}) {
            if (!candidate.empty() && is_retryable_stream_error(candidate))
                throw TransportError("stream error: " + candidate, retry_after);
        }
        const Json& detail =
            (e.contains("error") && !e["error"].is_null()) ? e.at("error") : e;
        throw Error("API error: " + clean_error(dump(detail)));
    }
    if (finished_) return;
    if (anthropic)
        anthropic_event(type, e);
    else
        responses_event(type, e);
}

Json Decoder::finish() {
    if (!finished_ || !blocks_.empty())
        throw TransportError("incomplete API stream; no tools were executed");
    bool truncated = false;
    if (stop_reason_ == "max_tokens" || stop_reason_ == "max_output_tokens") {
        if (calls_.empty() && !trim(text_).empty()) {
            truncated = true;
        } else {
            throw Error("model reached its output limit");
        }
    }
    if (stop_reason_ == "refusal") throw Error("model refused to respond");
    if (trim(text_).empty() && calls_.empty()) throw Error("empty assistant response");
    if (calls_.size() > 32) throw Error("too many tool calls in one model response");
    Json result = {{"type", "assistant"}, {"text", text_}, {"calls", calls_}, {"usage", usage_}};
    if (!phase_.empty()) result["phase"] = phase_;
    if (!commentary_.empty()) result["commentary"] = commentary_;
    if (truncated) {
        result["truncated"] = true;
        result["stop_reason"] = "max_output_tokens";
    }
    if (!opaque_.empty()) result["provider_opaque"] = std::move(opaque_);
    return result;
}
} // namespace protocol_detail

Json complete(const TransportOptions& config, const Json& body, const TextSink& output,
              const ProgressSink& progress, const std::function<bool()>& should_preempt,
              const ToolCallDoneSink& on_tool_call_done) {
    protocol_detail::Decoder decoder(
        output,
        [&](std::string text) { return protocol_detail::redact_error_text(std::move(text), config); },
        progress, on_tool_call_done);
    post(
        config, body,
        [&](const Json& e, const std::string& sse_event) {
            try {
                decoder.receive(e, config.protocol == ProtocolKind::AnthropicMessages, sse_event);
            } catch (const Json::exception& err) {
                throw TransportError(std::string("malformed API event: ") + err.what());
            }
        },
        [&] { return decoder.done(); }, should_preempt);
    return decoder.finish();
}
} // namespace kilncode
