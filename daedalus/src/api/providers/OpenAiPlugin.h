// SPDX-License-Identifier: BSL-1.0
// Native OpenAI Responses provider for API-key authentication.
#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "daedalus/ProviderPlugin.h"

namespace daedalus {

/// Stateless Chat Completions <-> Responses wire translation, kept separate
/// for hermetic unit tests.
struct OpenAiResponsesCodec {
    static void mutate_payload(nlohmann::json& payload,
                               const ProviderChatContext& ctx);
    static nlohmann::json normalize_response(const nlohmann::json& response);
    static ModelListParseResult parse_models(const nlohmann::json& body);
};

class OpenAiResponsesStreamParser final : public ProviderStreamParser {
public:
    explicit OpenAiResponsesStreamParser(std::weak_ptr<AgentSink> sink)
        : sink_(std::move(sink)) {}

    void on_chunk(std::string_view data) override;
    void finish() override;
    nlohmann::json synthesized_message() const override;
    const nlohmann::json& final_event() const noexcept override { return final_event_; }
    const nlohmann::json& accumulated_tool_calls() const noexcept override {
        return tool_calls_;
    }
    bool had_text_deltas() const noexcept override { return !text_.empty(); }

private:
    struct CallState {
        std::size_t index = 0;
        std::string call_id;
        std::string name;
        std::string arguments;
    };

    void process_line(std::string_view line);
    void dispatch_event();
    void handle_event(const std::string& event_name, const nlohmann::json& event);
    CallState& call_for(std::string_view item_id, const nlohmann::json* item = nullptr);
    void finish_response(const nlohmann::json& response, bool failed = false);

    std::weak_ptr<AgentSink> sink_;
    std::string buffer_;
    std::string event_name_;
    std::string event_data_;
    std::string text_;
    std::string reasoning_;
    nlohmann::json tool_calls_ = nlohmann::json::array();
    std::unordered_map<std::string, CallState> calls_;
    nlohmann::json final_event_;
    bool saw_terminal_ = false;
};

class OpenAiPlugin : public ProviderPlugin {
public:
    std::string name() const override { return "openai"; }
    bool matches(std::string_view host) const override;
    std::string default_base_url() const override { return "https://api.openai.com"; }
    std::string chat_endpoint() const override { return "/v1/responses"; }
    bool uses_responses_api() const override { return true; }

    void mutate_chat_payload(nlohmann::json& payload,
                             const ProviderChatContext& ctx) const override;
    nlohmann::json normalize_chat_response(const nlohmann::json& response) const override;
    std::unique_ptr<ProviderStreamParser>
        create_stream_parser(std::weak_ptr<AgentSink> sink) const override;
    ModelListParseResult parse_models_response(const nlohmann::json& body) const override;
    ErrorKind classify_api_error_type(std::string_view error_type) const override;
    std::vector<ThinkingLevel>
        supported_thinking_levels(std::string_view model_id) const override;
};

} // namespace daedalus
