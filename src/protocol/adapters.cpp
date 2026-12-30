#include "protocol/auth.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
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
    return {};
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

class Decoder {
    struct ToolSlot {
        std::optional<int64_t> output_index;
        std::string item_id;
        std::string call_id;
        Json item = Json::object();
        std::string streamed_args;
        bool done = false;
        bool target_emitted = false;
    };

    TextSink output_;
    std::function<std::string(std::string)> scrub_;
    ProgressSink progress_;
    StreamPhase current_phase_ = StreamPhase::Connecting;
    std::string current_tool_;
    std::string current_target_;
    bool phase_emitted_ = false;
    size_t ascii_rem_ = 0;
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
    std::set<int> target_emitted_blocks_;
    std::string stop_reason_;
    bool finished_ = false;

    std::string clean_error(std::string raw) const {
        if (scrub_) raw = scrub_(std::move(raw));
        return clip(raw, 500);
    }

    size_t consume_delta_tokens(std::string_view chunk) {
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

    void emit_phase(StreamPhase phase, std::string tool = {}, std::string target = {}) {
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
        progress_(ev);
    }

    void emit_delta(std::string_view chunk, bool visible,
                    std::string_view reasoning_summary = {}) {
        if (!progress_ || chunk.empty()) return;
        StreamProgress ev;
        ev.kind = StreamProgress::Kind::Delta;
        ev.phase = current_phase_;
        ev.tool_name = current_tool_;
        ev.tool_target = current_target_;
        if (!reasoning_summary.empty()) ev.reasoning_summary = std::string(reasoning_summary);
        ev.delta_bytes = chunk.size();
        ev.delta_tokens_est = consume_delta_tokens(chunk);
        ev.is_visible_text = visible;
        progress_(ev);
    }

    void emit_usage(bool anthropic) {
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
        progress_(ev);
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
        if (chunk.empty()) return;
        text_ += chunk;
        output_(chunk);
        emit_delta(chunk, true);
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

    bool try_finish_incomplete_max_tokens(const Json& response) {
        if (!tool_slots_.empty()) return false;
        auto items = arr_or(response, "output");
        std::set<std::string> seen_reasoning_ids;
        bool had_output_reasoning = false, had_output_text = false;
        std::string full;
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
                        full += str_or(part, "text");
                        had_output_text = true;
                    }
                    if (pt == "refusal") return false;
                }
            }
        }
        if (had_output_text) {
            if (!full.starts_with(text_))
                throw TransportError("final text conflicts with streamed output");
        }
        const std::string& candidate_text = had_output_text ? full : text_;
        if (trim(candidate_text).empty()) return false;
        usage(response);
        emit_usage(false);
        for (auto& item : pending_opaque) opaque_.push_back(std::move(item));
        for (const auto& r : done_reasoning_) {
            auto rid = str_or(r, "id");
            if (!rid.empty() ? !seen_reasoning_ids.contains(rid) : !had_output_reasoning)
                opaque_.push_back(r);
        }
        if (had_output_text) text(full.substr(text_.size()));
        stop_reason_ = "max_output_tokens";
        finished_ = true;
        return true;
    }

    void responses(const Json& response) {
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
            emit_usage(true);
            for (const auto& block : arr_or(e, "content"))
                anthropic_block(block);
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

  public:
    Decoder(TextSink output, std::function<std::string(std::string)> scrub,
            ProgressSink progress = {})
        : output_(std::move(output)), scrub_(std::move(scrub)), progress_(std::move(progress)) {}

    void receive(const Json& e, bool anthropic, const std::string& sse_event = {}) {
        auto type = str_or(e, "type");
        const bool is_error_event =
            sse_event == "error" || type == "error" ||
            (e.contains("error") && !e["error"].is_null());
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
        if (anthropic) {
            anthropic_event(type, e);
        } else if (type == "response.created" || type == "response.in_progress") {
            emit_phase(StreamPhase::Connecting);
            if (e.contains("response") && e["response"].is_object() &&
                e["response"].contains("usage") && e["response"]["usage"].is_object()) {
                usage(e["response"]);
                emit_usage(false);
            }
        } else if (type == "response.output_text.delta") {
            emit_phase(StreamPhase::Responding);
            text(str_or(e, "delta"));
        } else if (type == "response.reasoning_summary_text.delta") {
            emit_phase(StreamPhase::Thinking);
            auto chunk = str_or(e, "delta");
            emit_delta(chunk, false, chunk);
        } else if (type == "response.reasoning_text.delta") {
            emit_phase(StreamPhase::Thinking);
            emit_delta(str_or(e, "delta"), false);
        } else if (type == "response.output_item.added" && e.contains("item") &&
                   e["item"].is_object()) {
            auto item = e.at("item");
            auto itype = str_or(item, "type");
            if (itype == "reasoning") {
                emit_phase(StreamPhase::Thinking);
            } else if (itype == "message") {
                emit_phase(StreamPhase::Responding);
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

    bool done() const { return finished_; }

    Json finish() {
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
        Json result = {
            {"type", "assistant"}, {"text", text_}, {"calls", calls_}, {"usage", usage_}};
        if (truncated) {
            result["truncated"] = true;
            result["stop_reason"] = "max_output_tokens";
        }
        if (!opaque_.empty()) result["provider_opaque"] = std::move(opaque_);
        return result;
    }
};
} // namespace

Json complete(const TransportOptions& config, const Json& body, const TextSink& output,
              const ProgressSink& progress) {
    Decoder decoder(
        output, [&](std::string text) { return redact_error_text(std::move(text), config); },
        progress);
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
} // namespace kilncode
