// SPDX-License-Identifier: BSL-1.0
// Provider plugin for Strata's OpenAI-compatible local server.
#pragma once

#include "api/providers/OpenAiCompatiblePlugin.h"

namespace daedalus {

class StrataPlugin : public OpenAiCompatiblePlugin {
public:
    std::string name() const override { return "strata"; }
    std::string default_base_url() const override { return "http://127.0.0.1:8080"; }
    bool matches(std::string_view host) const override;
    bool requires_auth() const override { return false; }

    void mutate_chat_payload(nlohmann::json& payload,
                             const ProviderChatContext& ctx) const override;
    std::vector<ThinkingLevel>
        supported_thinking_levels(std::string_view model_id) const override;
    ModelListParseResult
        parse_models_response(const nlohmann::json& body) const override;
};

} // namespace daedalus
