// SPDX-License-Identifier: BSL-1.0
#include "api/providers/OpenAiPlugin.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <utility>

#include "api/ErrorMapping.h"
#include "daedalus/ChatGptCredentials.h"
#include "daedalus/AgentSink.h"

namespace daedalus {

using json = nlohmann::json;

namespace {

std::string lower(std::string_view value) {
    std::string out(value);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool contains_any(std::string_view value,
                  std::initializer_list<std::string_view> needles) {
    return std::any_of(needles.begin(), needles.end(), [value](std::string_view needle) {
        return value.find(needle) != std::string_view::npos;
    });
}

bool chat_compatible_model(std::string_view model_id) {
    const std::string id = lower(model_id);
    if (id.empty()) return false;
    if (contains_any(id, {"realtime", "transcribe", "tts", "embedding",
                          "moderation", "image", "audio", "sora", "whisper",
                          "deep-research", "search-preview"})) {
        return false;
    }
    return id.starts_with("gpt-") || id.starts_with("chatgpt-") ||
           id.starts_with("o1") || id.starts_with("o3") ||
           id.starts_with("o4") || id.starts_with("codex-") ||
           id.starts_with("gpt_");
}

json text_content(const json& content, bool assistant) {
    json parts = json::array();
    const char* text_type = assistant ? "output_text" : "input_text";
    if (content.is_string()) {
        if (!content.get_ref<const std::string&>().empty()) {
            parts.push_back({{"type", text_type}, {"text", content}});
        }
        return parts;
    }
    if (!content.is_array()) return parts;

    for (const auto& part : content) {
        if (part.is_string()) {
            parts.push_back({{"type", text_type}, {"text", part}});
            continue;
        }
        if (!part.is_object()) continue;
        const std::string type = part.value("type", "");
        if (type == "text" || type == "input_text" || type == "output_text") {
            if (part.contains("text")) {
                parts.push_back({{"type", text_type}, {"text", part["text"]}});
            }
        } else if (type == "image_url" || type == "input_image") {
            std::string url;
            if (part.contains("image_url")) {
                if (part["image_url"].is_string()) url = part["image_url"].get<std::string>();
                else if (part["image_url"].is_object()) url = part["image_url"].value("url", "");
            }
            if (!url.empty()) {
                json image = {{"type", "input_image"}, {"image_url", url}};
                if (part.contains("detail")) image["detail"] = part["detail"];
                else if (part["image_url"].is_object() && part["image_url"].contains("detail")) {
                    image["detail"] = part["image_url"]["detail"];
                }
                parts.push_back(std::move(image));
            }
        } else if (type == "input_file" || type == "file") {
            json file = part;
            file["type"] = "input_file";
            file.erase("text");
            parts.push_back(std::move(file));
        }
    }
    return parts;
}

void append_message(json& input, const json& message) {
    std::string role = message.value("role", "user");
    if (role == "system") role = "developer";
    if (role != "user" && role != "assistant" && role != "developer") return;

    json content = text_content(message.value("content", json()), role == "assistant");
    if (!content.empty()) {
        input.push_back({{"role", role}, {"content", std::move(content)}});
    }
    if (role != "assistant") return;

    const auto calls = message.value("tool_calls", json::array());
    if (!calls.is_array()) return;
    for (const auto& call : calls) {
        if (!call.is_object()) continue;
        const auto function = call.value("function", json::object());
        const std::string id = call.value("id", "");
        const std::string name = function.value("name", "");
        if (id.empty() || name.empty()) continue;
        input.push_back({
            {"type", "function_call"},
            {"call_id", id},
            {"name", name},
            {"arguments", function.value("arguments", "{}")}
        });
    }
}

void append_output_item_text(std::string& text, const json& item) {
    if (item.value("type", "") != "message") return;
    const auto content = item.value("content", json::array());
    if (!content.is_array()) return;
    for (const auto& part : content) {
        if (!part.is_object()) continue;
        const std::string type = part.value("type", "");
        if ((type == "output_text" || type == "text") && part.contains("text") &&
            part["text"].is_string()) {
            text += part["text"].get_ref<const std::string&>();
        }
    }
}

json chat_tool_call(const json& item, std::size_t index) {
    const std::string id = item.value("call_id", item.value("id", ""));
    return {
        {"id", id},
        {"index", index},
        {"type", "function"},
        {"function", {
            {"name", item.value("name", "")},
            {"arguments", item.value("arguments", "{}")}
        }}
    };
}

json normalized_usage(const json& response) {
    if (!response.contains("usage") || !response["usage"].is_object()) return nullptr;
    const auto& usage = response["usage"];
    const int prompt = usage.value("input_tokens", usage.value("prompt_tokens", 0));
    const int completion = usage.value("output_tokens", usage.value("completion_tokens", 0));
    json out = {
        {"prompt_tokens", prompt},
        {"completion_tokens", completion},
        {"total_tokens", usage.value("total_tokens", prompt + completion)}
    };
    if (usage.contains("input_tokens_details") || usage.contains("prompt_tokens_details")) {
        const auto details = usage.contains("input_tokens_details")
            ? usage["input_tokens_details"] : usage["prompt_tokens_details"];
        const auto cached = details.find("cached_tokens");
        if (cached != details.end() && cached->is_number_integer() && *cached >= 0 &&
            *cached <= prompt) {
            out["prompt_tokens_details"] = {{"cached_tokens", *cached}};
        }
    }
    if (usage.contains("output_tokens_details") || usage.contains("completion_tokens_details")) {
        const auto details = usage.contains("output_tokens_details")
            ? usage["output_tokens_details"] : usage["completion_tokens_details"];
        out["completion_tokens_details"] = {
            {"reasoning_tokens", details.is_object() ? details.value("reasoning_tokens", 0) : 0}
        };
    }
    return out;
}

void set_model_metadata(DiscoveredModel& model, const json& item) {
    model.owned_by = item.value("owned_by", "openai");
    if (item.contains("created") && item["created"].is_number()) {
        model.created = item["created"].get<std::int64_t>();
    }
    for (const char* key : {"context_length", "context_window", "max_context_tokens"}) {
        if (item.contains(key) && item[key].is_number_integer()) {
            model.context_length = item[key].get<std::int64_t>();
            break;
        }
    }
    for (const char* key : {"supports_vision", "supports_image_in"}) {
        if (item.contains(key) && item[key].is_boolean()) {
            model.supports_vision = model.supports_vision || item[key].get<bool>();
        }
    }
    if (item.contains("supports_reasoning") && item["supports_reasoning"].is_boolean()) {
        model.supports_reasoning = item["supports_reasoning"].get<bool>();
    }
    if (item.contains("capabilities") && item["capabilities"].is_object()) {
        const auto& caps = item["capabilities"];
        for (const char* key : {"image", "images", "image_input", "vision"}) {
            if (caps.contains(key) && caps[key].is_boolean()) {
                model.supports_vision = model.supports_vision || caps[key].get<bool>();
            }
        }
        for (const char* key : {"reasoning", "supports_reasoning"}) {
            if (caps.contains(key) && caps[key].is_boolean()) {
                model.supports_reasoning = model.supports_reasoning || caps[key].get<bool>();
            }
        }
    }
    if (item.contains("input_modalities") && item["input_modalities"].is_array()) {
        for (const auto& modality : item["input_modalities"]) {
            if (modality.is_string() && lower(modality.get<std::string>()).find("image") !=
                                            std::string::npos) {
                model.supports_vision = true;
            }
        }
    }
}

} // namespace

void OpenAiResponsesCodec::mutate_payload(json& payload,
                                          const ProviderChatContext& ctx,
                                          bool chatgpt_plan) {
    json input = json::array();
    const auto messages = payload.value("messages", json::array());
    if (messages.is_array()) {
        for (const auto& message : messages) {
            if (!message.is_object()) continue;
            if (message.value("role", "") == "tool") {
                json output = message.value("content", json());
                if (!output.is_string()) output = output.dump();
                input.push_back({
                    {"type", "function_call_output"},
                    {"call_id", message.value("tool_call_id", "")},
                    {"output", output}
                });
            } else {
                append_message(input, message);
            }
        }
    }
    payload.erase("messages");
    payload["input"] = std::move(input);

    const auto tools = payload.value("tools", json::array());
    json response_tools = json::array();
    if (tools.is_array()) {
        for (const auto& tool : tools) {
            if (!tool.is_object()) continue;
            if (tool.value("type", "") == "function" && tool.contains("function") &&
                tool["function"].is_object()) {
                json converted = tool["function"];
                converted["type"] = "function";
                response_tools.push_back(std::move(converted));
            } else if (tool.value("type", "") == "function" && tool.contains("name")) {
                response_tools.push_back(tool);
            }
        }
    }
    if (!response_tools.empty() || payload.contains("tools")) {
        payload["tools"] = std::move(response_tools);
    }

    if (payload.contains("max_tokens")) {
        if (!chatgpt_plan) payload["max_output_tokens"] = payload["max_tokens"];
        payload.erase("max_tokens");
    }
    if (chatgpt_plan) {
        payload.erase("max_output_tokens");
        payload.erase("max_completion_tokens");
        payload.erase("temperature");
        payload.erase("top_p");
        payload.erase("metadata");
        payload.erase("prompt_cache_retention");
        payload.erase("previous_response_id");
        payload.erase("user");
        payload.erase("safety_identifier");
    } else {
        if (payload.contains("max_completion_tokens") && !payload.contains("max_output_tokens")) {
            payload["max_output_tokens"] = payload["max_completion_tokens"];
        }
        payload.erase("max_completion_tokens");
    }
    if (!ctx.cache_key.empty()) payload["prompt_cache_key"] = ctx.cache_key;
    else if (chatgpt_plan) payload.erase("prompt_cache_key");
    payload.erase("stream_options");
    payload["store"] = false;
    payload["stream"] = chatgpt_plan || ctx.stream;

    switch (ctx.thinking_level) {
    case ThinkingLevel::None:
        payload["reasoning"] = {{"effort", "none"}};
        break;
    case ThinkingLevel::Low:
        payload["reasoning"] = {{"effort", "low"}};
        break;
    case ThinkingLevel::High:
        payload["reasoning"] = {{"effort", "high"}};
        break;
    case ThinkingLevel::Max:
        payload["reasoning"] = {{"effort", "xhigh"}};
        break;
    case ThinkingLevel::Default:
        payload.erase("reasoning");
        break;
    }
    payload.erase("reasoning_effort");
}

json OpenAiResponsesCodec::normalize_response(const json& response) {
    // §Responses (2026-12-12): successful terminal events carry "error": null.
    // Only forward actual errors to the agent's error handler.
    if (response.contains("error") && !response["error"].is_null()) return response;
    if (response.contains("choices")) {
        json normalized = response;
        normalized.erase("error");
        return normalized;
    }
    if (response.contains("response") && response["response"].is_object()) {
        return normalize_response(response["response"]);
    }

    json message = {{"role", "assistant"}, {"content", ""}};
    json calls = json::array();
    std::string text;
    const auto output = response.value("output", json::array());
    if (output.is_array()) {
        for (const auto& item : output) {
            if (!item.is_object()) continue;
            const std::string type = item.value("type", "");
            if (type == "message") {
                append_output_item_text(text, item);
            } else if (type == "function_call") {
                calls.push_back(chat_tool_call(item, calls.size()));
            }
        }
    }
    message["content"] = text;
    if (!calls.empty()) message["tool_calls"] = calls;

    std::string finish = calls.empty() ? "stop" : "tool_calls";
    if (response.value("status", "") == "incomplete") finish = "length";
    json choice = {
        {"index", 0},
        {"message", message},
        {"finish_reason", finish}
    };
    json out = {
        {"id", response.value("id", "")},
        {"model", response.value("model", "")},
        {"choices", json::array({choice})},
        {"usage", normalized_usage(response)}
    };
    if (response.contains("status")) out["status"] = response["status"];
    if (response.contains("incomplete_details")) out["incomplete_details"] = response["incomplete_details"];
    return out;
}

ModelListParseResult OpenAiResponsesCodec::parse_models(const json& body,
                                                         bool chatgpt_plan) {
    ModelListParseResult out;
    const json* items = nullptr;
    if (chatgpt_plan && body.contains("models") && body["models"].is_array()) {
        items = &body["models"];
    } else if (body.contains("data") && body["data"].is_array()) {
        items = &body["data"];
    } else {
        out.error = chatgpt_plan ? "missing or invalid 'models' array"
                                 : "missing or invalid 'data' array";
        return out;
    }

    for (const auto& item : *items) {
        if (!item.is_object()) continue;
        if (chatgpt_plan && item.contains("visibility") &&
            item.value("visibility", "") != "list") {
            continue;
        }
        const std::string id = chatgpt_plan
            ? item.value("slug", item.value("id", "")) : item.value("id", "");
        if (!chat_compatible_model(id)) continue;
        DiscoveredModel model;
        model.id = id;
        model.display_name = item.value("display_name", "");
        set_model_metadata(model, item);
        out.models.push_back(std::move(model));
    }
    return out;
}

void OpenAiPlugin::mutate_chat_payload(json& payload,
                                       const ProviderChatContext& ctx) const {
    OpenAiResponsesCodec::mutate_payload(payload, ctx, false);
}

json OpenAiPlugin::normalize_chat_response(const json& response) const {
    return OpenAiResponsesCodec::normalize_response(response);
}

std::unique_ptr<ProviderStreamParser>
OpenAiPlugin::create_stream_parser(std::weak_ptr<AgentSink> sink) const {
    return std::make_unique<OpenAiResponsesStreamParser>(std::move(sink));
}

ModelListParseResult OpenAiPlugin::parse_models_response(const json& body) const {
    return OpenAiResponsesCodec::parse_models(body, false);
}

bool OpenAiPlugin::matches(std::string_view host) const {
    return lower(host).find("api.openai.com") != std::string::npos;
}

ErrorKind OpenAiPlugin::classify_api_error_type(std::string_view error_type) const {
    if (error_type == "insufficient_scope" || error_type == "invalid_scope" ||
        error_type == "authentication_token_rejected" ||
        error_type == "token_rejected" || error_type == "refresh_token_reused" ||
        error_type == "invalid_grant" ||
        error_type == "subscription_sharing_invalid_user" ||
        error_type == "chatpass_v2_scope_not_authorized" ||
        error_type == "chatpass_v2_invalid_authorization_context" ||
        error_type == "subscription_sharing_user_not_eligible" ||
        error_type == "subscription_sharing_route_not_supported") {
        return ErrorKind::Auth;
    }
    if (error_type == "usage_limit_reached" || error_type == "quota_exceeded" ||
        error_type == "plan_usage_limit" || error_type == "rate_limit_exceeded" ||
        error_type == "subscription_sharing_usage_limit_exceeded") {
        return ErrorKind::RateLimited;
    }
    return error_kind_from_api_type(error_type);
}

std::vector<ThinkingLevel>
OpenAiPlugin::supported_thinking_levels(std::string_view model_id) const {
    if (!chat_compatible_model(model_id)) return {};
    return {ThinkingLevel::None, ThinkingLevel::Low,
            ThinkingLevel::High, ThinkingLevel::Max};
}

void ChatGptPlugin::mutate_chat_payload(json& payload,
                                        const ProviderChatContext& ctx) const {
    OpenAiResponsesCodec::mutate_payload(payload, ctx, true);
}

ModelListParseResult ChatGptPlugin::parse_models_response(const json& body) const {
    return OpenAiResponsesCodec::parse_models(body, true);
}

std::expected<std::string, std::string>
ChatGptPlugin::bearer_token(std::string_view configured_api_key) const {
    if (configured_api_key.starts_with(kChatGptOAuthPrefix)) {
        return ChatGptCredentials::access_token(configured_api_key);
    }
    return std::unexpected("ChatGPT provider has no OAuth account reference");
}

bool ChatGptPlugin::refresh_bearer_token(std::string_view configured_api_key,
                                         std::string_view rejected_token) {
    return configured_api_key.starts_with(kChatGptOAuthPrefix) &&
        ChatGptCredentials::access_token(configured_api_key, true, rejected_token).has_value();
}

// ---------------------------------------------------------------------------
// Responses streaming parser
// ---------------------------------------------------------------------------

void OpenAiResponsesStreamParser::on_chunk(std::string_view data) {
    buffer_.append(data);
    std::size_t pos = 0;
    while (true) {
        const std::size_t newline = buffer_.find('\n', pos);
        if (newline == std::string::npos) {
            if (pos > 0) buffer_.erase(0, pos);
            break;
        }
        std::string line = buffer_.substr(pos, newline - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        process_line(line);
        pos = newline + 1;
    }
}

void OpenAiResponsesStreamParser::finish() {
    if (!buffer_.empty()) {
        if (buffer_.back() == '\r') buffer_.pop_back();
        process_line(buffer_);
        buffer_.clear();
    }
    dispatch_event();
}

void OpenAiResponsesStreamParser::process_line(std::string_view line) {
    if (line.empty()) {
        dispatch_event();
        return;
    }
    if (line.starts_with(":")) return;
    if (line.starts_with("event:")) {
        line.remove_prefix(6);
        if (line.starts_with(" ")) line.remove_prefix(1);
        event_name_ = std::string(line);
        return;
    }
    if (line.starts_with("data:")) {
        line.remove_prefix(5);
        if (line.starts_with(" ")) line.remove_prefix(1);
        if (!event_data_.empty()) event_data_ += '\n';
        event_data_.append(line);
    }
}

void OpenAiResponsesStreamParser::dispatch_event() {
    if (event_data_.empty()) {
        event_name_.clear();
        return;
    }
    const std::string data = std::exchange(event_data_, {});
    const std::string name = std::exchange(event_name_, {});
    if (data == "[DONE]" || data == "DONE") return;
    try {
        const json event = json::parse(data);
        handle_event(name, event);
    } catch (const json::exception&) {
        // A partial SSE data buffer is completed by finish(). Malformed
        // terminal JSON is ignored here; absence of response.completed
        // drives the existing bounded transport-retry path.
    }
}

OpenAiResponsesStreamParser::CallState&
OpenAiResponsesStreamParser::call_for(std::string_view item_id, const json* item) {
    std::string key(item_id);
    if (key.empty() && item != nullptr) key = item->value("id", "");
    if (key.empty()) key = "call_" + std::to_string(tool_calls_.size());
    auto [it, inserted] = calls_.try_emplace(key);
    CallState& state = it->second;
    if (inserted) {
        state.index = tool_calls_.size();
        tool_calls_.push_back({
            {"id", key},
            {"index", state.index},
            {"type", "function"},
            {"function", {{"name", ""}, {"arguments", ""}}}
        });
    }
    if (item != nullptr) {
        const std::string call_id = item->value("call_id", "");
        if (!call_id.empty()) state.call_id = call_id;
        else if (state.call_id.empty()) state.call_id = item->value("id", key);
        const std::string name = item->value("name", "");
        if (!name.empty()) state.name = name;
        const std::string args = item->value("arguments", "");
        if (!args.empty()) state.arguments = args;
    } else if (state.call_id.empty()) {
        state.call_id = key;
    }
    auto& call = tool_calls_.at(state.index);
    call["id"] = state.call_id;
    call["function"]["name"] = state.name;
    call["function"]["arguments"] = state.arguments;
    return state;
}

void OpenAiResponsesStreamParser::handle_event(const std::string& event_name,
                                               const json& event) {
    if (!event.is_object() || saw_terminal_) return;
    const std::string type = event.value("type", event_name);
    if (type == "response.output_text.delta") {
        const std::string delta = event.value("delta", "");
        if (!delta.empty()) {
            text_ += delta;
            if (auto sink = sink_.lock()) sink->on_assistant_delta(delta);
        }
        return;
    }
    if (type == "response.reasoning_summary_text.delta" ||
        type == "response.reasoning_text.delta") {
        reasoning_ += event.value("delta", "");
        return;
    }
    if (type == "response.output_text.done") {
        if (text_.empty()) text_ = event.value("text", "");
        return;
    }
    if (type == "response.output_item.added" || type == "response.output_item.done") {
        const auto item = event.value("item", json::object());
        const std::string item_type = item.value("type", "");
        if (item_type == "function_call") {
            (void)call_for(event.value("item_id", item.value("id", "")), &item);
        } else if (item_type == "message" && type.ends_with(".done") && text_.empty()) {
            append_output_item_text(text_, item);
        }
        return;
    }
    if (type == "response.function_call_arguments.delta") {
        auto& state = call_for(event.value("item_id", ""));
        state.arguments += event.value("delta", "");
        tool_calls_.at(state.index)["function"]["arguments"] = state.arguments;
        return;
    }
    if (type == "response.function_call_arguments.done") {
        auto& state = call_for(event.value("item_id", ""));
        const std::string args = event.value("arguments", "");
        if (!args.empty()) state.arguments = args;
        if (state.name.empty()) state.name = event.value("name", "");
        tool_calls_.at(state.index)["function"]["name"] = state.name;
        tool_calls_.at(state.index)["function"]["arguments"] = state.arguments;
        return;
    }
    if (type == "response.completed" || type == "response.incomplete") {
        finish_response(event.value("response", json::object()), false);
        return;
    }
    if (type == "response.failed") {
        finish_response(event.value("response", json::object()), true);
        return;
    }
    if (type == "error") {
        json error = event.value("error", event);
        final_event_ = {{"error", {
            {"type", error.value("type", error.value("code", "api_error"))},
            {"message", error.value("message", "OpenAI Responses stream failed")}
        }}};
        saw_terminal_ = true;
    }
}

void OpenAiResponsesStreamParser::finish_response(const json& response, bool failed) {
    if (failed) {
        const json error = response.value("error", json::object());
        final_event_ = {{"error", {
            {"type", error.value("type", error.value("code", "response_failed"))},
            {"message", error.value("message", "OpenAI response failed")}
        }}};
        saw_terminal_ = true;
        return;
    }

    const auto output = response.value("output", json::array());
    if (output.is_array()) {
        for (const auto& item : output) {
            if (!item.is_object()) continue;
            const std::string type = item.value("type", "");
            if (type == "function_call") {
                call_for(item.value("id", ""), &item);
            } else if (type == "message" && text_.empty()) {
                append_output_item_text(text_, item);
            }
        }
    }
    final_event_ = OpenAiResponsesCodec::normalize_response(response);
    if (final_event_.contains("choices") && !final_event_["choices"].empty()) {
        final_event_["choices"][0]["message"] = synthesized_message();
        if (!tool_calls_.empty()) final_event_["choices"][0]["finish_reason"] = "tool_calls";
    }
    saw_terminal_ = true;
}

json OpenAiResponsesStreamParser::synthesized_message() const {
    json message = {{"role", "assistant"}, {"content", text_}};
    if (!reasoning_.empty()) message["reasoning_content"] = reasoning_;
    if (!tool_calls_.empty()) message["tool_calls"] = tool_calls_;
    return message;
}

} // namespace daedalus
