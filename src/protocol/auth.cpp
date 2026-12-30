#include "protocol/auth.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <curl/curl.h>
#include <memory>
#include <mutex>

namespace kilncode {
namespace {

std::string str_or(const Json& obj, const char* key, const std::string& fallback = {}) {
    if (!obj.is_object()) return fallback;
    auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : fallback;
}

bool is_env_name(std::string_view id) {
    return !id.empty() && id.size() <= 128 &&
           id.find_first_not_of(
               "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == id.npos;
}

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string trim_trailing_slash(std::string s) {
    while (s.ends_with('/'))
        s.pop_back();
    return s;
}

bool same_origin(const std::string& a, const std::string& b) {
    auto parse = [](const std::string& raw) -> std::tuple<bool, std::string, std::string, std::string> {
        std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> u(curl_url(), curl_url_cleanup);
        if (!u || curl_url_set(u.get(), CURLUPART_URL, raw.c_str(), 0) != CURLUE_OK)
            return {false, {}, {}, {}};
        auto part = [&](CURLUPart which, unsigned int flags = 0) -> std::string {
            char* val = nullptr;
            if (curl_url_get(u.get(), which, &val, flags) != CURLUE_OK || !val) return {};
            std::string s(val);
            curl_free(val);
            return lower_ascii(s);
        };
        auto scheme = part(CURLUPART_SCHEME);
        auto host = part(CURLUPART_HOST);
        auto port = part(CURLUPART_PORT, CURLU_DEFAULT_PORT);
        if (scheme.empty() || host.empty()) return {false, {}, {}, {}};
        return {true, scheme, host, port};
    };
    auto pa = parse(a);
    auto pb = parse(b);
    return std::get<0>(pa) && std::get<0>(pb) && std::get<1>(pa) == std::get<1>(pb) &&
           std::get<2>(pa) == std::get<2>(pb) && std::get<3>(pa) == std::get<3>(pb);
}

void validate_secret_value(std::string_view val, const std::string& env_name) {
    if (val.size() < 4) throw Error("请设置有效的 " + env_name);
    for (unsigned char c : val) {
        if (c <= 0x20 || c >= 0x7f) throw Error("请设置有效的 " + env_name);
    }
}

std::string require_secret(const std::string& env_name, const AuthContext& ctx) {
    auto it = ctx.secrets.find(env_name);
    if (it == ctx.secrets.end() || it->second.empty())
        throw Error("missing " + env_name + " for profile " + ctx.profile_name);
    validate_secret_value(it->second, env_name);
    return it->second;
}

void apply_extra_headers(const AuthSpec& spec, const AuthContext& ctx, TransportOptions& out) {
    std::set<std::string> seen;
    for (const auto& [name, val] : out.headers) {
        (void)val;
        seen.insert(lower_ascii(name));
    }
    auto push = [&](const std::string& name, const std::string& val) {
        auto key = lower_ascii(name);
        if (!seen.insert(key).second) throw Error("duplicate HTTP header: " + name);
        out.headers.emplace_back(name, val);
    };
    for (const auto& [name, val] : spec.static_headers)
        push(name, val);
    for (const auto& [name, env_name] : spec.secret_header_envs)
        push(name, require_secret(env_name, ctx));
    if (ctx.protocol == ProtocolKind::AnthropicMessages && !seen.contains("anthropic-version"))
        out.headers.emplace_back("anthropic-version", "2023-06-01");
}

std::string env_or_default(const char* name, const char* fallback) {
    auto p = std::getenv(name);
    return p && *p ? std::string(p) : std::string(fallback);
}

std::string discover_sprite_url(const AuthSpec& spec, const AuthContext& ctx,
                                const std::string& gateway, bool explicit_gateway) {
    std::string list_url = spec.discovery_url.empty() ? trim_trailing_slash(gateway) + "/list"
                                                      : spec.discovery_url;
    const std::string& origin_anchor =
        (!spec.discovery_url.empty() && !explicit_gateway) ? list_url : gateway;
    std::vector<std::pair<std::string, std::string>> headers;
    if (!spec.token_env.empty()) {
        headers.emplace_back("Authorization", "Bearer " + require_secret(spec.token_env, ctx));
    }
    if (!spec.api_version.empty()) {
        headers.emplace_back("Sprites-Api-Version", spec.api_version);
    }
    auto data = http_get_json(list_url, headers, true, ctx.sorted_secret_values, ctx.pump);
    Json items = Json::array();
    if (data.is_array())
        items = data;
    else if (data.is_object()) {
        for (const char* key : {"connectors", "data", "items"}) {
            if (data.contains(key) && data.at(key).is_array()) {
                items = data.at(key);
                break;
            }
        }
    }
    const auto want_provider = lower_ascii(spec.provider);
    for (const auto& entry : items) {
        if (!entry.is_object()) continue;
        if (entry.contains("connected") && entry.at("connected").is_boolean() &&
            !entry.at("connected").get<bool>())
            continue;
        auto id = str_or(entry, "id", str_or(entry, "connection_id"));
        auto prov = lower_ascii(str_or(entry, "provider", str_or(entry, "name")));
        bool match = false;
        if (!spec.connection_id.empty())
            match = (id == spec.connection_id);
        else if (!want_provider.empty())
            match = (prov == want_provider);
        if (!match) continue;
        for (const char* field : {"gateway_base_url", "base_url"}) {
            auto candidate = str_or(entry, field);
            if (candidate.empty()) continue;
            if (!same_origin(origin_anchor, candidate))
                throw Error("sprite connector discovery returned cross-origin URL for profile " +
                            ctx.profile_name);
            return candidate;
        }
    }
    throw Error("sprite connector not found for profile " + ctx.profile_name +
                (spec.connection_id.empty() ? " (provider=" + spec.provider + ")"
                                            : " (connection_id=" + spec.connection_id + ")"));
}

void resolve_none(const AuthSpec& spec, const AuthContext& ctx, TransportOptions& out) {
    out.base_url = ctx.base_url;
    out.anonymous = true;
    out.allow_internal_http = false;
    out.endpoint_path = spec.endpoint_path;
    out.append_v1 = spec.append_v1;
    out.auth_label = "none";
    apply_extra_headers(spec, ctx, out);
}

void resolve_api_key(const AuthSpec& spec, const AuthContext& ctx, TransportOptions& out) {
    out.base_url = ctx.base_url;
    out.allow_internal_http = false;
    out.endpoint_path = spec.endpoint_path;
    out.append_v1 = spec.append_v1;
    if (spec.scheme == "none") {
        out.anonymous = true;
        out.auth_label = "none";
        apply_extra_headers(spec, ctx, out);
        return;
    }

    std::string chosen_var;
    std::string chosen_key;
    // Respect explicit clearing of the primary env (or first key_envs entry when primary is unset).
    if (!spec.primary_env.empty() && ctx.explicitly_cleared.contains(spec.primary_env))
        throw Error("missing " + spec.primary_env + " for profile " + ctx.profile_name);
    if (spec.primary_env.empty() && !spec.key_envs.empty() &&
        ctx.explicitly_cleared.contains(spec.key_envs.front()))
        throw Error("missing " + spec.key_envs.front() + " for profile " + ctx.profile_name);

    std::vector<std::string> order;
    if (!spec.primary_env.empty()) order.push_back(spec.primary_env);
    for (const auto& name : spec.key_envs) {
        if (std::find(order.begin(), order.end(), name) == order.end()) order.push_back(name);
    }
    for (const auto& name : order) {
        if (name != spec.primary_env && ctx.explicitly_cleared.contains(name)) continue;
        auto it = ctx.secrets.find(name);
        if (it != ctx.secrets.end() && !it->second.empty()) {
            chosen_var = name;
            chosen_key = it->second;
            break;
        }
    }
    if (chosen_key.empty()) {
        std::string expected = !spec.primary_env.empty()
                                   ? spec.primary_env
                                   : (order.empty() ? std::string("api_key_env") : order.front());
        throw Error("missing " + expected + " for profile " + ctx.profile_name);
    }
    validate_secret_value(chosen_key, chosen_var);

    out.api_key = chosen_key;
    out.anonymous = false;
    out.auth_label = chosen_var;

    std::string scheme = spec.scheme;
    if (scheme == "auto") {
        bool bearer_token = ctx.protocol == ProtocolKind::OpenAIResponses ||
                            chosen_var.ends_with("_AUTH_TOKEN") ||
                            chosen_var.ends_with("_BEARER_TOKEN");
        scheme = bearer_token ? "bearer" : "x-api-key";
    }

    if (scheme == "bearer") {
        out.headers.emplace_back("Authorization", "Bearer " + chosen_key);
    } else if (scheme == "x-api-key") {
        out.headers.emplace_back("x-api-key", chosen_key);
    } else if (scheme == "header") {
        std::string val =
            spec.header_prefix.empty() ? chosen_key : spec.header_prefix + " " + chosen_key;
        out.headers.emplace_back(spec.header_name, val);
    } else if (scheme == "query") {
        out.query_suffix = url_encode(spec.query_param) + "=" + url_encode(chosen_key);
    } else {
        throw Error("unsupported auth scheme: " + scheme);
    }
    apply_extra_headers(spec, ctx, out);
}

void resolve_sprite_connector(const AuthSpec& spec, const AuthContext& ctx, TransportOptions& out) {
    out.allow_internal_http = true;
    out.anonymous = true;
    out.endpoint_path = spec.endpoint_path;
    out.append_v1 = spec.append_v1;
    const char* env_gw = std::getenv("SPRITES_GATEWAY_URL");
    const bool has_env_gw = env_gw && *env_gw;
    const bool explicit_gateway = !spec.gateway_url.empty() || has_env_gw;
    std::string gateway = spec.gateway_url.empty()
                              ? env_or_default("SPRITES_GATEWAY_URL",
                                               "http://sprite.internal/v1/gateway")
                              : spec.gateway_url;
    if (spec.discover || ctx.base_url == "auto") {
        out.base_url = discover_sprite_url(spec, ctx, gateway, explicit_gateway);
    } else if (explicit_gateway) {
        std::string built = trim_trailing_slash(gateway);
        if (!spec.provider.empty()) built += "/" + spec.provider;
        if (!spec.connection_id.empty()) built += "/" + spec.connection_id;
        out.base_url = built;
    } else if (!ctx.base_url.empty()) {
        out.base_url = ctx.base_url;
    } else {
        std::string built = trim_trailing_slash(gateway);
        if (!spec.provider.empty()) built += "/" + spec.provider;
        if (!spec.connection_id.empty()) built += "/" + spec.connection_id;
        out.base_url = built;
    }
    if (!spec.token_env.empty()) {
        auto tok = require_secret(spec.token_env, ctx);
        out.api_key = tok;
        out.headers.emplace_back("Authorization", "Bearer " + tok);
    }
    if (!spec.api_version.empty()) out.headers.emplace_back("Sprites-Api-Version", spec.api_version);
    out.auth_label = "sprite_connector:" + (spec.provider.empty() ? "custom" : spec.provider);
    apply_extra_headers(spec, ctx, out);
}

struct AuthRegistry {
    std::mutex mu;
    std::map<std::string, AuthResolver> providers;
    AuthRegistry() {
        providers["none"] = resolve_none;
        providers["api_key"] = resolve_api_key;
        providers["sprite_connector"] = resolve_sprite_connector;
    }
};

AuthRegistry& auth_registry() {
    static AuthRegistry reg;
    return reg;
}

} // namespace

void register_auth_provider(const std::string& kind, AuthResolver resolver) {
    if (kind.empty() || !resolver) throw Error("invalid auth provider registration");
    auto& reg = auth_registry();
    std::lock_guard lock(reg.mu);
    reg.providers[kind] = std::move(resolver);
}

bool has_auth_provider(const std::string& kind) {
    auto& reg = auth_registry();
    std::lock_guard lock(reg.mu);
    return reg.providers.contains(kind);
}

void resolve_auth(const AuthSpec& spec, const AuthContext& ctx, TransportOptions& out) {
    AuthResolver fn;
    {
        auto& reg = auth_registry();
        std::lock_guard lock(reg.mu);
        auto it = reg.providers.find(spec.kind);
        if (it == reg.providers.end())
            throw Error("unsupported auth kind: " + spec.kind + " for profile " + ctx.profile_name);
        fn = it->second;
    }
    out.secret_values = ctx.sorted_secret_values;
    fn(spec, ctx, out);
}

std::string url_encode(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

void validate_header_name(std::string_view name) {
    if (name.empty() || name.size() > 128) throw Error("invalid auth header name");
    for (unsigned char c : name) {
        if (c <= 32 || c >= 127 || c == ':' || c == '\r' || c == '\n')
            throw Error("invalid character in auth header name: " + std::string(name));
    }
    auto lower = lower_ascii(name);
    if (lower == "content-type" || lower == "host" || lower == "content-length" ||
        lower == "transfer-encoding")
        throw Error("reserved HTTP header cannot be overridden: " + std::string(name));
}

void validate_header_value(std::string_view value) {
    for (unsigned char c : value) {
        if (c == '\0' || c == '\r' || c == '\n' || (c < 0x20 && c != '\t') || c == 0x7f)
            throw Error("invalid control character in auth header value");
    }
}

bool is_internal_http_host(std::string_view host) {
    auto lower = lower_ascii(host);
    if (lower == "sprite.internal") return true;
    static constexpr std::string_view kSuffix = ".internal";
    if (lower.size() <= kSuffix.size() || !lower.ends_with(kSuffix)) return false;
    auto prefix = std::string_view(lower).substr(0, lower.size() - kSuffix.size());
    if (prefix.empty() || prefix.front() == '.' || prefix.back() == '.') return false;
    bool prev_dot = false;
    for (unsigned char c : prefix) {
        if (c == '.') {
            if (prev_dot) return false;
            prev_dot = true;
        } else if (std::isalnum(c) || c == '-') {
            prev_dot = false;
        } else {
            return false;
        }
    }
    return true;
}

std::vector<std::string> AuthSpec::env_vars() const {
    std::vector<std::string> out;
    auto push = [&](const std::string& name) {
        if (!name.empty() && std::find(out.begin(), out.end(), name) == out.end())
            out.push_back(name);
    };
    push(primary_env);
    for (const auto& name : key_envs)
        push(name);
    for (const auto& [h, env_name] : secret_header_envs)
        push(env_name);
    push(token_env);
    return out;
}

std::string AuthSpec::display_source(const std::string& resolved_env) const {
    if (kind == "none") return "none";
    if (kind == "sprite_connector")
        return "sprite_connector:" + (provider.empty() ? "custom" : provider) +
               (connection_id.empty() ? "" : "/" + connection_id);
    if (!resolved_env.empty()) return resolved_env;
    if (!primary_env.empty()) return primary_env;
    if (!key_envs.empty()) return key_envs.front();
    return kind;
}

AuthSpec AuthSpec::parse(const std::string& profile_name, const Json& d) {
    auto check_path = [&](std::string_view p, const char* label) {
        if (p.find_first_of("?#@\\") != std::string_view::npos ||
            p.find("..") != std::string_view::npos)
            throw Error(profile_name + ": invalid " + label);
        for (unsigned char c : p) {
            if (c <= 0x20 || c >= 0x7f) throw Error(profile_name + ": invalid " + label);
        }
    };
    auto check_segment = [&](std::string_view s, const char* label) {
        if (s == "." || s == ".." || s.find("..") != std::string_view::npos ||
            s.find_first_of("/?#@\\") != std::string_view::npos)
            throw Error(profile_name + ": invalid " + label);
        for (unsigned char c : s) {
            if (c <= 0x20 || c >= 0x7f) throw Error(profile_name + ": invalid " + label);
        }
    };
    if (d.contains("api_key") || d.contains("access_token") || d.contains("token"))
        throw Error("invalid profile " + profile_name +
                    "; use api_key_env or auth.api_key_envs instead of inline secrets");
    AuthSpec spec;
    if (d.contains("api_key_env") && !d.at("api_key_env").is_null()) {
        if (!d.at("api_key_env").is_string())
            throw Error(profile_name + ": api_key_env must be a string");
        spec.primary_env = d.at("api_key_env").get<std::string>();
        if (!spec.primary_env.empty() && !is_env_name(spec.primary_env))
            throw Error("invalid api_key_env for profile " + profile_name);
    }
    if (d.contains("endpoint_path") && !d.at("endpoint_path").is_null()) {
        if (!d.at("endpoint_path").is_string())
            throw Error(profile_name + ": endpoint_path must be a string");
        spec.endpoint_path = d.at("endpoint_path").get<std::string>();
        if (!spec.endpoint_path.empty()) check_path(spec.endpoint_path, "endpoint_path");
    }
    if (d.contains("append_v1") && !d.at("append_v1").is_null()) {
        if (!d.at("append_v1").is_boolean())
            throw Error(profile_name + ": append_v1 must be a boolean");
        spec.append_v1 = d.at("append_v1").get<bool>();
    }
    if (!d.contains("auth") || d.at("auth").is_null()) {
        if (!spec.primary_env.empty()) {
            spec.kind = "api_key";
            spec.key_envs.push_back(spec.primary_env);
        } else {
            spec.kind = "none";
        }
        return spec;
    }
    const auto& auth = d.at("auth");
    if (!auth.is_object()) throw Error(profile_name + ": auth must be an object");
    if (auth.contains("api_key") || auth.contains("access_token") || auth.contains("token"))
        throw Error(profile_name + ": inline secrets are forbidden in auth; use env var names");
    spec.kind = auth.contains("kind") && !auth.at("kind").is_null()
                    ? (auth.at("kind").is_string() ? auth.at("kind").get<std::string>()
                                                   : throw Error(profile_name + ": invalid auth.kind"))
                    : (spec.primary_env.empty() && !auth.contains("api_key_envs") ? "none" : "api_key");
    if (!has_auth_provider(spec.kind))
        throw Error("unsupported auth kind: " + spec.kind + " for profile " + profile_name);
    if (auth.contains("scheme") && !auth.at("scheme").is_null()) {
        if (!auth.at("scheme").is_string()) throw Error(profile_name + ": auth.scheme must be string");
        spec.scheme = auth.at("scheme").get<std::string>();
    }
    if (spec.scheme != "auto" && spec.scheme != "bearer" && spec.scheme != "x-api-key" &&
        spec.scheme != "header" && spec.scheme != "query" && spec.scheme != "none")
        throw Error(profile_name + ": unsupported auth.scheme: " + spec.scheme);
    if (auth.contains("api_key_envs") && !auth.at("api_key_envs").is_null()) {
        if (!auth.at("api_key_envs").is_array())
            throw Error(profile_name + ": auth.api_key_envs must be an array");
        for (const auto& item : auth.at("api_key_envs")) {
            if (!item.is_string() || !is_env_name(item.get<std::string>()))
                throw Error(profile_name + ": invalid entry in auth.api_key_envs");
            spec.key_envs.push_back(item.get<std::string>());
        }
    }
    if (spec.kind == "api_key" && spec.scheme != "none" && spec.primary_env.empty() &&
        spec.key_envs.empty())
        throw Error(profile_name + ": auth.kind=api_key requires api_key_env or auth.api_key_envs");
    if (auth.contains("header") && !auth.at("header").is_null()) {
        if (!auth.at("header").is_string()) throw Error(profile_name + ": auth.header must be string");
        spec.header_name = auth.at("header").get<std::string>();
        validate_header_name(spec.header_name);
    }
    if (auth.contains("prefix") && !auth.at("prefix").is_null()) {
        if (!auth.at("prefix").is_string()) throw Error(profile_name + ": auth.prefix must be string");
        spec.header_prefix = auth.at("prefix").get<std::string>();
        validate_header_value(spec.header_prefix);
    }
    if (spec.scheme == "header" && spec.header_name.empty())
        throw Error(profile_name + ": auth.scheme=header requires auth.header");
    if (auth.contains("query_param") && !auth.at("query_param").is_null()) {
        if (!auth.at("query_param").is_string())
            throw Error(profile_name + ": auth.query_param must be string");
        spec.query_param = auth.at("query_param").get<std::string>();
        if (spec.query_param.empty() ||
            spec.query_param.find_first_not_of(
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") !=
                std::string::npos)
            throw Error(profile_name + ": invalid auth.query_param");
    }
    if (auth.contains("headers") && !auth.at("headers").is_null()) {
        if (!auth.at("headers").is_object())
            throw Error(profile_name + ": auth.headers must be an object");
        for (const auto& [k, v] : auth.at("headers").items()) {
            validate_header_name(k);
            if (!v.is_string()) throw Error(profile_name + ": auth.headers value must be string");
            validate_header_value(v.get<std::string>());
            spec.static_headers[k] = v.get<std::string>();
        }
    }
    if (auth.contains("header_envs") && !auth.at("header_envs").is_null()) {
        if (!auth.at("header_envs").is_object())
            throw Error(profile_name + ": auth.header_envs must be an object");
        for (const auto& [k, v] : auth.at("header_envs").items()) {
            validate_header_name(k);
            if (!v.is_string() || !is_env_name(v.get<std::string>()))
                throw Error(profile_name + ": auth.header_envs value must be a valid env var name");
            spec.secret_header_envs[k] = v.get<std::string>();
        }
    }
    if (auth.contains("endpoint_path") && !auth.at("endpoint_path").is_null()) {
        if (!auth.at("endpoint_path").is_string())
            throw Error(profile_name + ": auth.endpoint_path must be string");
        spec.endpoint_path = auth.at("endpoint_path").get<std::string>();
        if (!spec.endpoint_path.empty()) check_path(spec.endpoint_path, "auth.endpoint_path");
    }
    if (auth.contains("append_v1") && !auth.at("append_v1").is_null()) {
        if (!auth.at("append_v1").is_boolean())
            throw Error(profile_name + ": auth.append_v1 must be boolean");
        spec.append_v1 = auth.at("append_v1").get<bool>();
    }
    if (spec.kind == "sprite_connector") {
        for (auto field :
             {std::pair{"provider", &spec.provider},
              std::pair{"connection_id", &spec.connection_id},
              std::pair{"gateway_url", &spec.gateway_url},
              std::pair{"discovery_url", &spec.discovery_url},
              std::pair{"token_env", &spec.token_env},
              std::pair{"api_version", &spec.api_version}}) {
            if (auth.contains(field.first) && !auth.at(field.first).is_null()) {
                if (!auth.at(field.first).is_string())
                    throw Error(profile_name + ": auth." + std::string(field.first) +
                                " must be string");
                *field.second = auth.at(field.first).get<std::string>();
            }
        }
        if (!spec.provider.empty()) check_segment(spec.provider, "auth.provider");
        if (!spec.connection_id.empty()) check_segment(spec.connection_id, "auth.connection_id");
        if (!spec.token_env.empty() && !is_env_name(spec.token_env))
            throw Error(profile_name + ": invalid auth.token_env");
        if (!spec.api_version.empty()) validate_header_value(spec.api_version);
        if (auth.contains("discover") && !auth.at("discover").is_null()) {
            if (!auth.at("discover").is_boolean())
                throw Error(profile_name + ": auth.discover must be boolean");
            spec.discover = auth.at("discover").get<bool>();
        }
    }
    return spec;
}

} // namespace kilncode
