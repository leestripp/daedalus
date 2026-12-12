// SPDX-License-Identifier: BSL-1.0
#include <iostream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <daedalus/ProviderPlugin.h>
#include <daedalus/ProviderRegistry.h>

using json = nlohmann::json;

namespace {
int failures = 0;
#define EXPECT(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ \
                  << " EXPECT(" #cond ")\n"; \
        ++failures; \
    } \
} while (0)

void test_resolution_and_discovery() {
    auto plugin = daedalus::ProviderRegistry::resolve(
        "Strata", "http://ubuntu-pc:8083");
    EXPECT(plugin != nullptr);
    EXPECT(plugin->name() == "strata");
    EXPECT(plugin->requires_auth() == false);

    const json body = {
        {"object", "list"},
        {"data", json::array({
            {{"id", "qwen3.8-flash-next-iq3_xxs"}, {"context_length", 262144}},
            {{"id", "unrelated-model"}}
        })}
    };
    const auto parsed = plugin->parse_models_response(body);
    EXPECT(parsed.error.empty());
    EXPECT(parsed.models.size() == 2);
    EXPECT(parsed.models[0].supports_reasoning);
    EXPECT(parsed.models[0].context_length == 262144);
    EXPECT(!parsed.models[1].supports_reasoning);
}

void test_thinking_levels() {
    auto plugin = daedalus::ProviderRegistry::plugin_for_name("strata");
    const auto levels = plugin->supported_thinking_levels(
        "qwen3.8-flash-next-iq3_xxs");
    EXPECT(levels == std::vector<daedalus::ThinkingLevel>({
        daedalus::ThinkingLevel::None,
        daedalus::ThinkingLevel::Low,
        daedalus::ThinkingLevel::High}));
    EXPECT(plugin->supported_thinking_levels("other-model").empty());

    daedalus::ProviderChatContext ctx;
    ctx.model_id = "qwen3.8-flash-next-iq3_xxs";
    ctx.stream = true;
    ctx.cache_key = "gtk-chat";
    EXPECT(!plugin->uses_responses_api());
    ctx.thinking_level = daedalus::ThinkingLevel::None;
    json payload = {{"stream", true}};
    plugin->mutate_chat_payload(payload, ctx);
    EXPECT(payload["chat_template_kwargs"]["enable_thinking"] == false);
    EXPECT(!payload.contains("reasoning_effort"));
    EXPECT(!payload.contains("prompt_cache_key"));
    EXPECT(!payload.contains("prompt_cache_retention"));
    EXPECT(payload["stream_options"]["include_usage"] == true);

    ctx.thinking_level = daedalus::ThinkingLevel::Low;
    plugin->mutate_chat_payload(payload, ctx);
    EXPECT(payload["reasoning_effort"] == "low");
    EXPECT(!payload.contains("chat_template_kwargs"));

    ctx.thinking_level = daedalus::ThinkingLevel::High;
    plugin->mutate_chat_payload(payload, ctx);
    EXPECT(payload["reasoning_effort"] == "high");

    // Default leaves the server's xhigh default alone; Max is not advertised
    // as a distinct Qwen3.8 level.
    ctx.thinking_level = daedalus::ThinkingLevel::Max;
    payload.erase("reasoning_effort");
    plugin->mutate_chat_payload(payload, ctx);
    EXPECT(!payload.contains("reasoning_effort"));
}

void test_one_shot_compression() {
    auto plugin = daedalus::ProviderRegistry::plugin_for_name("strata");
    daedalus::ProviderChatContext ctx;
    ctx.model_id = "qwen3.8-flash-next-iq3_xxs";
    ctx.stream = false;
    ctx.one_shot = true;
    ctx.thinking_level = daedalus::ThinkingLevel::High;
    json payload = {
        {"stream", false},
        {"reasoning_effort", "high"},
        {"max_tokens", 1500}
    };
    plugin->mutate_chat_payload(payload, ctx);
    EXPECT(payload["strata_checkpoint"] == false);
    EXPECT(payload["chat_template_kwargs"]["enable_thinking"] == false);
    EXPECT(!payload.contains("reasoning_effort"));
    EXPECT(!payload.contains("stream_options"));
    EXPECT(payload["max_tokens"] == 1500);
}
} // namespace

int main() {
    test_resolution_and_discovery();
    test_thinking_levels();
    test_one_shot_compression();
    if (failures != 0) return 1;
    std::cout << "all Strata plugin tests passed\n";
    return 0;
}
