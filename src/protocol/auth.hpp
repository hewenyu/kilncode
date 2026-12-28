#pragma once
#include "core/common.hpp"
#include <map>
#include <set>
#include <string>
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
    // Preserved raw auth object for custom providers registered via register_auth_provider().
    Json raw_config = Json::object();

    std::vector<std::string> env_vars() const;
    std::string display_source(const std::string& resolved_env = {}) const;
    static AuthSpec parse(const std::string& profile_name, const Json& profile_def);
    static AuthSpec parse(const std::string& profile_name, const Json& profile_def, ProtocolKind) {
        return parse(profile_name, profile_def);
    }
};

struct AuthContext {
    std::string profile_name;
    std::string base_url;
    ProtocolKind protocol = ProtocolKind::OpenAIResponses;
    const std::map<std::string, std::string>& secrets;
    const std::set<std::string>& explicitly_cleared;
    const std::vector<std::string>& sorted_secret_values;
    std::function<void()> pump;
};

using AuthResolver = std::function<void(const AuthSpec&, const AuthContext&, TransportOptions&)>;

// Extensibility hook for future OAuth, IAM, mTLS, or enterprise credential providers.
void register_auth_provider(const std::string& kind, AuthResolver resolver);
bool has_auth_provider(const std::string& kind);
void resolve_auth(const AuthSpec& spec, const AuthContext& ctx, TransportOptions& out);

std::string url_encode(std::string_view value);
void validate_header_name(std::string_view name);
void validate_header_value(std::string_view value);
bool is_internal_http_host(std::string_view host);

}
