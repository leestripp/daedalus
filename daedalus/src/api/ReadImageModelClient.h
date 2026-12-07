#pragma once

#include <cstddef>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "daedalus/settings.h"

namespace daedalus {

/// Identity of the main agent's currently active model. Used only to decide
/// whether read_image can retain its legacy attachment path.
struct ReadImageMainModel {
    std::string provider;
    std::string model_name;
    std::string model_id;
    std::string user_agent = "daedalus/1.0";
};

struct ReadImageDescription {
    std::string text;
    nlohmann::json usage = nlohmann::json::object();
};

/// One-shot, empty-context client for a dedicated read_image provider/model.
/// It owns no Messages, tools, main-agent system prompt, or conversation
/// history. Each describe() call creates exactly one non-streaming request.
class ReadImageModelClient {
public:
    explicit ReadImageModelClient(
        ResolvedModelConfig config,
        std::string user_agent = "daedalus/1.0",
        std::size_t max_response_bytes = 5'000'000,
        ThinkingLevel thinking_level = ThinkingLevel::Default);

    /// Send the image and the agent's question to the configured vision model.
    /// Throws std::runtime_error on cancellation, transport/HTTP failure,
    /// malformed responses, or an empty description. No request payload or
    /// image bytes are included in exception messages.
    [[nodiscard]] ReadImageDescription describe(
        std::string_view data_uri,
        std::string_view agent_prompt,
        std::stop_token stop_token = {}) const;

private:
    ResolvedModelConfig config_;
    std::string user_agent_;
    std::size_t max_response_bytes_;
    ThinkingLevel thinking_level_;
};

using ReadImageProgressCallback = std::function<void(std::string_view)>;

/// Route one successful read_image tool result through the selected dedicated
/// model when its effective provider/model pair differs from the main model.
/// Empty selections and identical pairs return `result` unchanged, preserving
/// the legacy pending-image attachment flow byte-for-byte.
///
/// On a dedicated route the data_uri is always erased before return, including
/// configuration, cancellation, transport, and provider failures. Success adds
/// only textual description/provider/model/usage metadata. Failures become an
/// actionable error result and never silently fall back to the main model.
[[nodiscard]] nlohmann::json process_read_image_result(
    const SettingsStore* settings_store,
    const ReadImageMainModel& main_model,
    nlohmann::json result,
    std::stop_token stop_token = {},
    const ReadImageProgressCallback& progress = {});

} // namespace daedalus
