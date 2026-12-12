#include "api/ReadImageModelClient.h"

#include <stdexcept>
#include <utility>

#include "api/HttpSession.h"
#include "core/Utf8Utils.h"
#include "daedalus/ProviderPlugin.h"
#include "daedalus/ProviderRegistry.h"

namespace daedalus {
namespace {

using json = nlohmann::json;

constexpr std::size_t kMaxDescriptionBytes = 64 * 1024;
constexpr std::size_t kMaxProviderErrorBytes = 2 * 1024;

constexpr std::string_view kVisionInstructions = R"(You are the dedicated vision model for an agent's read_image tool. This is an isolated, one-shot request: no earlier conversation or tools are available.

Inspect the entire image carefully, including edges, small text, and background details. Answer the agent's question using specific visual evidence from the image. Transcribe relevant visible text accurately and preserve its meaningful layout where practical. Describe any issues, errors, anomalies, or visual/layout defects in detail, including where they appear and why they matter. If none are apparent, explicitly say so. Do not invent details that are not visible; clearly identify uncertainty or unreadable content.)";

std::string bounded_utf8(std::string_view input, std::size_t max_bytes) {
    std::string valid = utf8_sanitize_replace_invalid(std::string(input));
    return utf8_truncate(valid, max_bytes);
}

std::string provider_error_message(long status, const std::string& body) {
    std::string detail;
    try {
        const auto parsed = json::parse(body);
        if (const auto error = parsed.find("error");
            error != parsed.end() && error->is_object()) {
            if (const auto message = error->find("message");
                message != error->end() && message->is_string()) {
                detail = message->get<std::string>();
            }
        } else if (const auto message = parsed.find("message");
                   message != parsed.end() && message->is_string()) {
            detail = message->get<std::string>();
        }
    } catch (...) {
        // A non-JSON provider error is still useful when safely bounded.
        detail = body;
    }
    if (detail.empty()) detail = "empty provider error response";
    return "HTTP " + std::to_string(status) + ": "
        + bounded_utf8(detail, kMaxProviderErrorBytes);
}

std::string extract_text(const json& content) {
    if (content.is_string()) return content.get<std::string>();
    if (!content.is_array()) return {};

    std::string text;
    for (const auto& part : content) {
        if (!part.is_object()) continue;
        const auto value = part.find("text");
        if (value != part.end() && value->is_string()) {
            if (!text.empty()) text += '\n';
            text += value->get<std::string>();
        }
    }
    return text;
}

std::string endpoint_url(const ResolvedModelConfig& config) {
    if (config.host.empty()) {
        throw std::invalid_argument("read_image provider host is empty");
    }
    if (config.chat_endpoint.empty()) {
        throw std::invalid_argument("read_image provider chat endpoint is empty");
    }
    if (config.host.back() == '/' && config.chat_endpoint.front() == '/') {
        return config.host + config.chat_endpoint.substr(1);
    }
    return config.host + config.chat_endpoint;
}

std::shared_ptr<ProviderPlugin> resolve_plugin(const ResolvedModelConfig& config) {
    if (!config.plugin.empty()) {
        if (auto plugin = ProviderRegistry::plugin_for_name(config.plugin)) {
            // Match LLMClient's narrow legacy migration rule: pre-Strata rows
            // may still pin the generic plugin, while an intentional generic
            // pin remains authoritative for every other provider.
            if (config.plugin != "openai-compatible"
                || ProviderRegistry::resolve(config.provider, config.host)->name()
                    != "strata") {
                return plugin;
            }
        }
    }
    return ProviderRegistry::resolve(config.provider, config.host);
}

bool is_same_main_model(const ReadImageMainModel& main,
                        const ReadImageModelSelection& selection,
                        const ResolvedModelConfig& resolved) {
    // Model ids and provider labels are configuration identifiers, not display
    // names: exact comparison prevents accidentally sharing a conversation with
    // an endpoint that merely looks similar.
    return !main.provider.empty() && !main.model_id.empty()
        && selection.provider == main.provider
        && resolved.model_id == main.model_id;
}

} // namespace

ReadImageModelClient::ReadImageModelClient(
    ResolvedModelConfig config,
    std::string user_agent,
    std::size_t max_response_bytes,
    ThinkingLevel thinking_level)
    : config_(std::move(config))
    , user_agent_(std::move(user_agent))
    , max_response_bytes_(max_response_bytes)
    , thinking_level_(thinking_level) {
    if (config_.model_id.empty()) {
        throw std::invalid_argument("read_image model id is empty");
    }
    if (max_response_bytes_ == 0) {
        throw std::invalid_argument("read_image response limit must be positive");
    }
}

ReadImageDescription ReadImageModelClient::describe(
    std::string_view data_uri,
    std::string_view agent_prompt,
    std::stop_token stop_token) const {
    if (stop_token.stop_requested()) {
        throw std::runtime_error("read_image request cancelled");
    }
    if (data_uri.empty()) {
        throw std::invalid_argument("read_image data URI is empty");
    }

    const auto plugin = resolve_plugin(config_);
    json history = json::array({
        {
            {"role", "system"},
            {"content", kVisionInstructions},
        },
        {
            {"role", "user"},
            {"content", json::array({
                {
                    {"type", "text"},
                    {"text", agent_prompt.empty()
                        ? "Describe this image and answer the inspection instructions above."
                        : std::string(agent_prompt)},
                },
                {
                    {"type", "image_url"},
                    {"image_url", {{"url", data_uri}}},
                },
            })},
        },
    });
    plugin->sanitize_history(history);

    json payload = {
        {"model", config_.model_id},
        {"messages", std::move(history)},
        {"stream", false},
        {"temperature", plugin->clamp_temperature(
            config_.model_id, config_.temperature)},
    };
    ProviderChatContext context;
    context.model_id = config_.model_id;
    context.model_name = config_.name;
    context.provider = config_.provider;
    context.base_url = config_.host;
    context.stream = plugin->requires_streaming();
    context.one_shot = true;
    context.temperature = config_.temperature;
    context.thinking_level = thinking_level_;
    context.preserve_explicit_thinking_level =
        thinking_level_ != ThinkingLevel::Default;
    plugin->mutate_chat_payload(payload, context);

    net::HttpRequest request;
    if (plugin->uses_responses_api()) {
        ResolvedModelConfig responses_config = config_;
        responses_config.chat_endpoint = plugin->chat_endpoint();
        request.url = endpoint_url(responses_config);
    } else {
        request.url = endpoint_url(config_);
    }
    request.method = "POST";
    request.body = payload.dump();
    const bool stream_response = payload.value("stream", false);
    request.headers = {
        "Content-Type: application/json",
        stream_response ? "Accept: text/event-stream" : "Accept: application/json",
    };
    std::unique_ptr<ProviderStreamParser> stream_parser;
    if (stream_response) {
        stream_parser = plugin->create_stream_parser({});
        request.stream_callback = [&stream_parser](std::string_view chunk) {
            if (stream_parser) stream_parser->on_chunk(chunk);
        };
    }
    if (!config_.api_key.empty()) {
        auto token = plugin->bearer_token(config_.api_key);
        if (!token) throw std::runtime_error(token.error());
        request.bearer_token = std::move(*token);
    }
    request.timeout_seconds = config_.timeout_seconds;
    request.follow_redirects = true;
    request.user_agent = user_agent_;
    request.max_response_bytes = max_response_bytes_;

    auto response = net::HttpSession::get_instance()
        .submit_cancellable(request, stop_token).get();
    if (!response) {
        if (response.error() == net::HttpError::Cancelled
            || stop_token.stop_requested()) {
            throw std::runtime_error("read_image request cancelled");
        }
        throw std::runtime_error(
            std::string("read_image provider request failed: ")
            + net::to_string(response.error()));
    }
    if (!response->ok()) {
        throw std::runtime_error(
            provider_error_message(response->status_code, response->body));
    }
    if (response->body_truncated) {
        throw std::runtime_error(
            "read_image provider response exceeded the configured "
            + std::to_string(max_response_bytes_) + " byte limit");
    }

    json parsed;
    try {
        if (stream_response) {
            if (stream_parser) stream_parser->finish();
            parsed = stream_parser ? stream_parser->final_event() : json();
        } else {
            parsed = plugin->normalize_chat_response(json::parse(response->body));
        }
    } catch (const json::exception&) {
        throw std::runtime_error(
            "read_image provider returned malformed or non-JSON success response");
    }

    if (parsed.is_object() && parsed.contains("error")) {
        throw std::runtime_error(provider_error_message(200, parsed.dump()));
    }
    const auto choices = parsed.find("choices");
    if (choices == parsed.end() || !choices->is_array() || choices->empty()) {
        throw std::runtime_error("read_image provider response has no choices");
    }
    const auto& choice = choices->front();
    const auto message = choice.find("message");
    if (message == choice.end() || !message->is_object()) {
        throw std::runtime_error("read_image provider response has no message");
    }
    const auto content = message->find("content");
    if (content == message->end()) {
        throw std::runtime_error("read_image provider response has no content");
    }

    ReadImageDescription output;
    output.text = extract_text(*content);
    if (output.text.empty()) {
        throw std::runtime_error("read_image provider returned an empty description");
    }
    output.text = bounded_utf8(output.text, kMaxDescriptionBytes);
    if (output.text.empty()) {
        throw std::runtime_error("read_image provider returned invalid text");
    }

    if (const auto usage = parsed.find("usage");
        usage != parsed.end() && usage->is_object()) {
        for (const char* key : {"prompt_tokens", "completion_tokens", "total_tokens"}) {
            const auto value = usage->find(key);
            if (value != usage->end() && value->is_number_integer()) {
                output.usage[key] = *value;
            }
        }
    }
    return output;
}

json process_read_image_result(
    const SettingsStore* settings_store,
    const ReadImageMainModel& main_model,
    json result,
    std::stop_token stop_token,
    const ReadImageProgressCallback& progress) {
    if (!settings_store || !result.is_object()
        || result.value("status", "") == "error"
        || !result.contains("data_uri") || !result["data_uri"].is_string()
        || result["data_uri"].get_ref<const std::string&>().empty()) {
        return result;
    }

    const auto selection = settings_store->get_read_image_model_selection();
    if (selection.empty()) return result;

    const auto resolved = settings_store->resolve_read_image_model();
    if (resolved && is_same_main_model(main_model, selection, *resolved)) {
        return result;
    }

    // From this point onward the main model must never receive or retain the
    // image payload, even when the dedicated route cannot be completed.
    const std::string data_uri = result["data_uri"].get<std::string>();
    result.erase("data_uri");
    result["image_data_removed"] = true;
    result["note"] =
        "The image was handled only by the dedicated read_image provider/model. "
        "Its base64 payload and isolated image request are not kept in the main "
        "conversation history or attached to the main model's next request.";
    result["read_image_provider"] = selection.provider;
    result["read_image_model"] = selection.model_name;

    if (!resolved) {
        result["status"] = "error";
        result["message"] =
            "read_image override is stale or invalid: configured model '"
            + selection.model_name + "' is missing or does not belong to provider '"
            + selection.provider + "'. Select a valid provider/model pair or clear "
              "the override; the image was not sent to the main model.";
        return result;
    }

    result["read_image_model"] = resolved->model_id;
    try {
        if (progress) {
            progress("Inspecting image with " + resolved->provider + " — "
                     + resolved->model_id);
        }
        std::size_t max_response_bytes = 5'000'000;
        try {
            max_response_bytes = settings_store->get_max_response_size();
        } catch (...) {
            // Keep the safe default when the optional setting cannot be read.
        }
        ReadImageModelClient client(
            *resolved, main_model.user_agent, max_response_bytes,
            settings_store->get_read_image_thinking_level());
        auto description = client.describe(
            data_uri, result.value("prompt", ""), stop_token);
        result["description"] = std::move(description.text);
        if (!description.usage.empty()) {
            result["read_image_usage"] = std::move(description.usage);
        }
        result["read_image_route"] = "dedicated";
    } catch (const std::exception& error) {
        result["status"] = "error";
        result["message"] =
            "Dedicated read_image model '" + resolved->provider + " — "
            + resolved->model_id + "' failed: "
            + bounded_utf8(error.what(), kMaxProviderErrorBytes)
            + ". The image was not sent to the main model.";
    }
    return result;
}

} // namespace daedalus
