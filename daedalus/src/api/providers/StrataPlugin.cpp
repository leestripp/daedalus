// SPDX-License-Identifier: BSL-1.0
#include "api/providers/StrataPlugin.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace daedalus {
namespace {

std::string lower(std::string_view value) {
    std::string out(value);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool is_qwen_flash_next(std::string_view model_id) {
    const auto id = lower(model_id);
    // Strata also accepts the arbitrary alias "strata": one server loads
    // exactly one model and ignores model-id matching. Its documented
    // default model is Qwen3.8-Flash-Next.
    return id.find("qwen3.8") != std::string::npos || id == "strata";
}

} // namespace

bool StrataPlugin::matches(std::string_view host) const {
    return lower(host).find("strata") != std::string::npos;
}

void StrataPlugin::mutate_chat_payload(nlohmann::json& payload,
                                       const ProviderChatContext& ctx) const {
    OpenAiCompatiblePlugin::mutate_chat_payload(payload, ctx);

    if (ctx.one_shot) {
        // Compression is a standalone request, not a new turn of the main
        // conversation. Do not checkpoint it or leave it as the live chat.
        // Disable thinking as well: Qwen3.8 defaults to xhigh and can spend
        // the complete summary budget on reasoning_content, yielding no
        // summary in content at all.
        payload["strata_checkpoint"] = false;
        payload["chat_template_kwargs"] = {{"enable_thinking", false}};
        payload.erase("reasoning_effort");
        return;
    }

    if (!is_qwen_flash_next(ctx.model_id)) return;
    switch (ctx.thinking_level) {
    case ThinkingLevel::None:
        payload["chat_template_kwargs"] = {{"enable_thinking", false}};
        payload.erase("reasoning_effort");
        break;
    case ThinkingLevel::Low:
        payload["reasoning_effort"] = "low";
        payload.erase("chat_template_kwargs");
        break;
    case ThinkingLevel::High:
        // Strata 0.1.x maps high to Qwen3.8's xhigh; newer releases use
        // high directly. Medium has no distinct ThinkingLevel enum value.
        payload["reasoning_effort"] = "high";
        payload.erase("chat_template_kwargs");
        break;
    case ThinkingLevel::Default:
    case ThinkingLevel::Max:
        break; // Max is not a separate Qwen3.8 level; use the server default.
    }
}

std::vector<ThinkingLevel>
StrataPlugin::supported_thinking_levels(std::string_view model_id) const {
    if (is_qwen_flash_next(model_id)) {
        return {ThinkingLevel::None, ThinkingLevel::Low, ThinkingLevel::High};
    }
    return {};
}

ModelListParseResult
StrataPlugin::parse_models_response(const nlohmann::json& body) const {
    auto result = OpenAiCompatiblePlugin::parse_models_response(body);
    for (auto& model : result.models) {
        model.supports_reasoning = model.supports_reasoning ||
                                   is_qwen_flash_next(model.id);
    }
    return result;
}

} // namespace daedalus
