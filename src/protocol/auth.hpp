#pragma once
#include "core/auth_spec.hpp"
#include "core/types.hpp"
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace kilncode {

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
TransportOptions wire_transport(const Settings& cfg, const ModelProfile& profile,
                                const Pump& pump = {});

} // namespace kilncode
