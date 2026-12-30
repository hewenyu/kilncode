#pragma once
#include "core/common.hpp"
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace kilncode {

struct AuthSpec {
    std::string kind = "none";
    std::string scheme = "auto";
    std::string primary_env;
    std::vector<std::string> key_envs;
    std::string header_name;
    std::string header_prefix;
    std::string query_param = "api_key";
    std::map<std::string, std::string> static_headers;
    std::map<std::string, std::string> secret_header_envs;
    // Fly.io Sprite Connector fields (kind == "sprite_connector")
    std::string provider;
    std::string connection_id;
    std::string gateway_url;
    std::string discovery_url;
    std::string token_env;
    std::string api_version;
    bool discover = false;
    // Endpoint shaping
    std::string endpoint_path;
    bool append_v1 = true;

    std::vector<std::string> env_vars() const;
    std::string display_source(const std::string& resolved_env = {}) const;
    static AuthSpec parse(const std::string& profile_name, const Json& profile_def);
};

bool is_supported_auth_kind(const std::string& kind);
void register_auth_kind(const std::string& kind);

std::string url_encode(std::string_view value);
void validate_header_name(std::string_view name);
void validate_header_value(std::string_view value);
bool is_internal_http_host(std::string_view host);
void validate_url(const std::string& url, bool allow_internal_http, bool allow_query = false);
void validate_base_url(const std::string& url);
std::string api_key_endpoint(const std::string& url, ProtocolKind protocol, const AuthSpec& auth);

} // namespace kilncode
