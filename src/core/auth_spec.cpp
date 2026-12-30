#include "core/auth_spec.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <curl/curl.h>
#include <memory>
#include <mutex>
#include <set>

namespace kilncode {
namespace {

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

struct AuthKindRegistry {
    std::mutex mu;
    std::set<std::string> kinds{"none", "api_key", "sprite_connector"};
};

AuthKindRegistry& auth_kind_registry() {
    static AuthKindRegistry reg;
    return reg;
}

} // namespace

void register_auth_kind(const std::string& kind) {
    if (kind.empty()) throw Error("invalid auth provider registration");
    auto& reg = auth_kind_registry();
    std::lock_guard lock(reg.mu);
    reg.kinds.insert(kind);
}

bool is_supported_auth_kind(const std::string& kind) {
    auto& reg = auth_kind_registry();
    std::lock_guard lock(reg.mu);
    return reg.kinds.contains(kind);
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

void validate_url(const std::string& url, bool allow_internal_http, bool allow_query) {
    if (url.empty() || url.find_first_of("#\r\n\t ") != url.npos ||
        (!allow_query && url.find('?') != url.npos))
        throw Error("invalid base_url");
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> parsed(curl_url(), curl_url_cleanup);
    if (!parsed || curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), 0) != CURLUE_OK)
        throw Error("invalid base_url");
    auto get_part = [&](CURLUPart which) -> std::string {
        char* val = nullptr;
        if (curl_url_get(parsed.get(), which, &val, 0) != CURLUE_OK || !val) return {};
        std::string out(val);
        curl_free(val);
        return out;
    };
    if (!get_part(CURLUPART_USER).empty() || !get_part(CURLUPART_PASSWORD).empty())
        throw Error("invalid base_url");
    auto scheme = lower_ascii(get_part(CURLUPART_SCHEME));
    auto host = lower_ascii(get_part(CURLUPART_HOST));
    if (host.empty()) throw Error("invalid base_url");
    // Validate optional port explicitly.
    char* port_ptr = nullptr;
    auto port_rc = curl_url_get(parsed.get(), CURLUPART_PORT, &port_ptr, 0);
    if (port_rc == CURLUE_OK && port_ptr) {
        std::string_view pv(port_ptr);
        int port_num = 0;
        auto pr = std::from_chars(pv.data(), pv.data() + pv.size(), port_num);
        curl_free(port_ptr);
        if (pr.ec != std::errc{} || pr.ptr != pv.data() + pv.size() || port_num < 1 ||
            port_num > 65535)
            throw Error("invalid base_url");
    }
    bool loopback = host == "127.0.0.1" || host == "localhost" || host == "::1" || host == "[::1]";
    bool internal = allow_internal_http && is_internal_http_host(host);
    if (scheme != "https" && !(scheme == "http" && (loopback || internal)))
        throw Error("base_url must use HTTPS (except localhost)");
}

void validate_base_url(const std::string& url) {
    validate_url(url, false);
}

// Preview the same request path without resolving credentials or adding a query.
std::string api_key_endpoint(const std::string& raw_url, ProtocolKind protocol,
                             const AuthSpec& auth) {
    std::string url = raw_url;
    while (url.ends_with('/'))
        url.pop_back();
    validate_url(url, false, false);
    if (!auth.endpoint_path.empty()) {
        std::string path = auth.endpoint_path;
        if (!path.starts_with('/')) path.insert(path.begin(), '/');
        url += path;
        validate_url(url, false, false);
    } else {
        if (auth.append_v1 && !url.ends_with("/v1")) url += "/v1";
        url += (protocol == ProtocolKind::OpenAIResponses ? "/responses" : "/messages");
    }
    return url;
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
    if (!is_supported_auth_kind(spec.kind))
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
