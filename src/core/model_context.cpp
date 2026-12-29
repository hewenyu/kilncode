#include "core/model_context.hpp"
#include "assets.hpp"
#include "core/common.hpp"

namespace kilncode {
ContextHint public_context(const std::string& model) {
    static const auto snapshot = Json::parse(assets::model_context);
    const auto& models = snapshot.at("models");
    auto it = models.find(model);
    if (it == models.end()) return {};
    return {it->at(0).get<uint32_t>(), it->at(1).get<bool>()};
}
} // namespace kilncode
