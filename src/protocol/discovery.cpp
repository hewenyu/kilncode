#include "core/types.hpp"
#include "protocol/protocol.hpp"
#include <set>

namespace kilncode {
std::vector<std::string> discover_models(const std::string& url, const std::string& key,
                                         const Pump& tick,
                                         std::map<std::string, uint32_t>& advertised,
                                         ProtocolKind protocol, std::string_view key_env) {
    advertised.clear();
    validate_base_url(url);
    auto path = api_key_endpoint(url, protocol, {});
    path.replace(path.rfind('/'), std::string::npos, "/models");
    std::vector<std::pair<std::string, std::string>> headers;
    if (!key.empty()) {
        validate_provider_key(key);
        const bool bearer = protocol == ProtocolKind::OpenAIResponses ||
                            key_env.ends_with("_AUTH_TOKEN") ||
                            key_env.ends_with("_BEARER_TOKEN");
        if (bearer)
            headers.emplace_back("Authorization", "Bearer " + key);
        else
            headers.emplace_back("x-api-key", key);
    }
    if (protocol == ProtocolKind::AnthropicMessages)
        headers.emplace_back("anthropic-version", "2023-06-01");
    const auto reply = http_get_json(path, headers, false, {key}, tick);
    const auto& items = reply.contains("data")     ? reply.at("data")
                        : reply.contains("models") ? reply.at("models")
                                                   : reply;
    std::set<std::string> seen;
    std::vector<std::string> ids;
    if (items.is_array()) {
        for (const auto& item : items) {
            const auto& value = item.contains("id") ? item.at("id") : item;
            if (!value.is_string()) continue;
            auto id = value.get<std::string>();
            if (!valid_provider_model(id) || (!key.empty() && id.find(key) != id.npos) ||
                !seen.insert(id).second)
                continue;
            ids.push_back(id);
            for (auto field : {"context_length", "context_window", "max_context_length"}) {
                if (!item.contains(field)) continue;
                const auto& n = item.at(field);
                if (n.is_number_integer() && n >= 64 && n <= 16000000) {
                    advertised[id] = n.get<uint32_t>();
                    break;
                }
            }
            if (ids.size() == 1024) break;
        }
    }
    return ids;
}
} // namespace kilncode
