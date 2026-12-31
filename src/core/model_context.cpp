#include "core/model_context.hpp"
#include "assets.hpp"
#include "core/common.hpp"
#include <algorithm>
#include <charconv>
#include <string_view>
#include <vector>

namespace kilncode {
namespace {

bool is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

size_t skip_ws(std::string_view s, size_t pos) {
    while (pos < s.size() && is_ws(s[pos])) ++pos;
    return pos;
}

std::string encode_snapshot_key(std::string_view model) {
    std::string out;
    out.reserve(model.size() + 2);
    out.push_back('"');
    static constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : model) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case ')':
            // Matches cmake/generate_assets.cmake raw-string escaping of config/model-context.json.
            out += "\\u0029";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                out += "\\u00";
                out.push_back(hex[c >> 4]);
                out.push_back(hex[c & 0x0f]);
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

// Slice the flat `"models": { ... }` object from the embedded snapshot without parsing the
// entire 190 KiB JSON tree on every CLI startup. Returns empty if the layout is non-canonical,
// in which case public_context() falls back to Json::parse.
std::string_view canonical_models_slice(std::string_view snapshot) {
    const size_t key = snapshot.find("\"models\"");
    if (key == std::string_view::npos) return {};
    size_t pos = skip_ws(snapshot, key + 8);
    if (pos >= snapshot.size() || snapshot[pos] != ':') return {};
    pos = skip_ws(snapshot, pos + 1);
    if (pos >= snapshot.size() || snapshot[pos] != '{') return {};
    const size_t open = pos;

    size_t end = snapshot.size();
    while (end > open && is_ws(snapshot[end - 1])) --end;
    if (end <= open || snapshot[end - 1] != '}') return {};
    --end;
    while (end > open && is_ws(snapshot[end - 1])) --end;
    if (end <= open || snapshot[end - 1] != '}') return {};
    const size_t close = end - 1;

    const std::string_view body = snapshot.substr(open, close - open + 1);
    if (body.find('{', 1) != std::string_view::npos || body.find('}') != body.size() - 1) return {};
    for (size_t esc = body.find('\\'); esc != std::string_view::npos;
         esc = body.find('\\', esc)) {
        if (esc + 1 >= body.size()) return {};
        const char next = body[esc + 1];
        if (next == '"' || next == '\\') {
            esc += 2;
        } else if (body.substr(esc, 6) == "\\u0029") {
            esc += 6;
        } else {
            return {};
        }
    }
    return body;
}

// The updater writes one sorted ID per line. Keep views from each opening quote
// to the end of the static snapshot so parse_pair can also see the final brace.
// Escaped quotes, multiple keys per line or a different sort order use Json::parse.
std::vector<std::string_view> model_index(std::string_view body) {
    std::vector<std::string_view> rows;
    for (size_t pos = skip_ws(body, 1); pos < body.size() && body[pos] != '}';) {
        const auto row = body.substr(pos);
        const auto newline = row.find('\n');
        const auto line = row.substr(0, newline);
        if (row.front() != '"' || std::count(line.begin(), line.end(), '"') != 2 ||
            (!rows.empty() && rows.back() >= row))
            return {};
        rows.push_back(row);
        if (newline == row.npos) break;
        pos = skip_ws(body, pos + newline + 1);
    }
    return rows;
}

bool parse_pair(std::string_view body, size_t pos, ContextHint& out) {
    pos = skip_ws(body, pos);
    if (pos >= body.size() || body[pos] != ':') return false;
    pos = skip_ws(body, pos + 1);
    if (pos >= body.size() || body[pos] != '[') return false;
    pos = skip_ws(body, pos + 1);

    uint32_t limit = 0;
    const auto [num_end, ec] =
        std::from_chars(body.data() + pos, body.data() + body.size(), limit);
    if (ec != std::errc{} || num_end == body.data() + pos) return false;
    pos = skip_ws(body, static_cast<size_t>(num_end - body.data()));
    if (pos >= body.size() || body[pos] != ',') return false;
    pos = skip_ws(body, pos + 1);

    bool disputed = false;
    if (body.substr(pos).starts_with("true")) {
        disputed = true;
        pos += 4;
    } else if (body.substr(pos).starts_with("false")) {
        disputed = false;
        pos += 5;
    } else {
        return false;
    }
    pos = skip_ws(body, pos);
    if (pos >= body.size() || body[pos] != ']') return false;
    pos = skip_ws(body, pos + 1);
    if (pos >= body.size() || (body[pos] != ',' && body[pos] != '}')) return false;
    out = {limit, disputed};
    return true;
}

ContextHint fallback_lookup(const std::string& model) {
    static const auto snapshot = Json::parse(assets::model_context());
    const auto& models = snapshot.at("models");
    auto it = models.find(model);
    if (it == models.end()) return {};
    return {it->at(0).get<uint32_t>(), it->at(1).get<bool>()};
}

} // namespace

ContextHint public_context(const std::string& model) {
    static const auto rows = model_index(canonical_models_slice(assets::model_context()));
    if (rows.empty()) return fallback_lookup(model);

    const auto needle = encode_snapshot_key(model);
    const auto row = std::lower_bound(rows.begin(), rows.end(), needle);
    if (row == rows.end() || !row->starts_with(needle)) return {};
    ContextHint hint;
    return parse_pair(*row, needle.size(), hint) ? hint : fallback_lookup(model);
}
} // namespace kilncode
