#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "api/providers/OpenAiPlugin.h"
#include "daedalus/AgentSink.h"
#include "daedalus/ProviderRegistry.h"

using json = nlohmann::json;
using daedalus::OpenAiPlugin;
using daedalus::OpenAiResponsesCodec;
using daedalus::OpenAiResponsesStreamParser;
using daedalus::ProviderChatContext;
using daedalus::ThinkingLevel;

namespace {
struct Sink final : daedalus::AgentSink {
    std::string text;
    void on_assistant_delta(std::string_view delta) noexcept override {
        text.append(delta);
    }
};

ProviderChatContext context(bool stream = true) {
    ProviderChatContext ctx;
    ctx.model_id = "gpt-test";
    ctx.stream = stream;
    return ctx;
}

std::string sse(std::string_view type, const json& body) {
    json event = body;
    event["type"] = type;
    return "event: " + std::string(type) + "\ndata: " + event.dump() + "\n\n";
}
}

TEST_CASE("ChatGPT Responses payload translates full tool/image history") {
    json payload = {
        {"model", "gpt-test"},
        {"temperature", 0.7},
        {"max_tokens", 123},
        {"metadata", {{"private", "no"}}},
        {"messages", json::array({
            {{"role", "system"}, {"content", "rules"}},
            {{"role", "user"}, {"content", json::array({
                {{"type", "text"}, {"text", "look"}},
                {{"type", "image_url"}, {"image_url", {{"url", "data:image/png;base64,AA=="}}}}
            })}},
            {{"role", "assistant"}, {"content", "working"}, {"tool_calls", json::array({
                {{"id", "call-1"}, {"type", "function"}, {"function", {
                    {"name", "read_file"}, {"arguments", "{\"path\":\"a\"}"}
                }}}
            })}},
            {{"role", "tool"}, {"tool_call_id", "call-1"}, {"content", "contents"}},
            {{"role", "assistant"}, {"content", "done"}}
        })},
        {"tools", json::array({
            {{"type", "function"}, {"function", {
                {"name", "read_file"}, {"description", "Read"},
                {"parameters", {{"type", "object"}}}, {"strict", true}
            }}}
        })}
    };
    auto ctx = context(false);
    ctx.thinking_level = ThinkingLevel::High;
    OpenAiResponsesCodec::mutate_payload(payload, ctx, true);

    CHECK_FALSE(payload.contains("messages"));
    CHECK_FALSE(payload.contains("temperature"));
    CHECK_FALSE(payload.contains("max_tokens"));
    CHECK_FALSE(payload.contains("max_output_tokens"));
    CHECK_FALSE(payload.contains("metadata"));
    CHECK(payload["stream"] == true);
    CHECK(payload["store"] == false);
    CHECK(payload["reasoning"]["effort"] == "high");
    REQUIRE(payload["input"].size() == 6);
    CHECK(payload["input"][0]["role"] == "developer");
    CHECK(payload["input"][0]["content"][0]["type"] == "input_text");
    CHECK(payload["input"][1]["content"][1]["type"] == "input_image");
    CHECK(payload["input"][1]["content"][1]["image_url"] == "data:image/png;base64,AA==");
    CHECK(payload["input"][2]["content"][0]["type"] == "output_text");
    CHECK(payload["input"][3]["type"] == "function_call");
    CHECK(payload["input"][3]["call_id"] == "call-1");
    CHECK(payload["input"][4]["type"] == "function_call_output");
    CHECK(payload["input"][4]["output"] == "contents");
    CHECK(payload["tools"][0]["name"] == "read_file");
    CHECK(payload["tools"][0]["strict"] == true);
    CHECK_FALSE(payload["tools"][0].contains("function"));
}

TEST_CASE("API-key Responses payload preserves supported controls") {
    json payload = {
        {"model", "gpt-test"}, {"messages", json::array({
            {{"role", "user"}, {"content", "hello"}}
        })},
        {"stream", false}, {"temperature", 0.2}, {"max_tokens", 50}
    };
    auto ctx = context(false);
    ctx.thinking_level = ThinkingLevel::Max;
    OpenAiResponsesCodec::mutate_payload(payload, ctx, false);
    CHECK(payload["stream"] == false);
    CHECK(payload["temperature"] == 0.2);
    CHECK(payload["max_output_tokens"] == 50);
    CHECK_FALSE(payload.contains("max_tokens"));
    CHECK(payload["reasoning"]["effort"] == "xhigh");
}

TEST_CASE("Buffered Responses output normalizes text calls and usage") {
    const json response = {
        {"id", "resp-1"}, {"model", "gpt-test"}, {"status", "completed"}, {"error", nullptr},
        {"output", json::array({
            {{"type", "message"}, {"content", json::array({
                {{"type", "output_text"}, {"text", "hello "}},
                {{"type", "output_text"}, {"text", "world"}}
            })}},
            {{"type", "function_call"}, {"id", "fc-1"}, {"call_id", "call-1"},
             {"name", "lookup"}, {"arguments", "{\"x\":1}"}}
        })},
        {"usage", {
            {"input_tokens", 11}, {"output_tokens", 7}, {"total_tokens", 18},
            {"input_tokens_details", {{"cached_tokens", 5}}},
            {"output_tokens_details", {{"reasoning_tokens", 3}}}
        }}
    };
    const json out = OpenAiResponsesCodec::normalize_response(response);
    CHECK(out["choices"][0]["message"]["content"] == "hello world");
    CHECK(out["choices"][0]["message"]["tool_calls"][0]["id"] == "call-1");
    CHECK(out["choices"][0]["message"]["tool_calls"][0]["function"]["arguments"] == "{\"x\":1}");
    CHECK(out["choices"][0]["finish_reason"] == "tool_calls");
    CHECK(out["usage"]["prompt_tokens"] == 11);
    CHECK(out["usage"]["completion_tokens"] == 7);
    CHECK(out["usage"]["prompt_tokens_details"]["cached_tokens"] == 5);
    CHECK(out["usage"]["completion_tokens_details"]["reasoning_tokens"] == 3);
}

TEST_CASE("Responses SSE parser handles fragmentation parallel calls and terminal usage") {
    auto sink = std::make_shared<Sink>();
    OpenAiResponsesStreamParser parser(sink);
    std::string wire;
    wire += sse("response.output_item.added", {
        {"item_id", "fc-1"}, {"item", {
            {"type", "function_call"}, {"id", "fc-1"}, {"call_id", "call-1"},
            {"name", "first"}, {"arguments", ""}
        }}
    });
    wire += sse("response.function_call_arguments.delta", {{"item_id", "fc-1"}, {"delta", "{\"a\":"}});
    wire += sse("response.function_call_arguments.delta", {{"item_id", "fc-1"}, {"delta", "1}"}});
    wire += sse("response.output_item.added", {
        {"item_id", "fc-2"}, {"item", {
            {"type", "function_call"}, {"id", "fc-2"}, {"call_id", "call-2"},
            {"name", "second"}, {"arguments", ""}
        }}
    });
    wire += sse("response.function_call_arguments.done", {{"item_id", "fc-2"}, {"name", "second"}, {"arguments", "[2]"}});
    wire += sse("response.output_text.delta", {{"item_id", "msg-1"}, {"delta", "all "}});
    wire += sse("response.output_text.delta", {{"item_id", "msg-1"}, {"delta", "done"}});
    const json terminal_response = {
        {"id", "resp-1"}, {"model", "gpt-test"}, {"status", "completed"}, {"error", nullptr},
        {"output", json::array({
            {{"type", "function_call"}, {"id", "fc-1"}, {"call_id", "call-1"},
             {"name", "first"}, {"arguments", "{\"a\":1}"}},
            {{"type", "function_call"}, {"id", "fc-2"}, {"call_id", "call-2"},
             {"name", "second"}, {"arguments", "[2]"}},
            {{"type", "message"}, {"content", json::array({
                {{"type", "output_text"}, {"text", "all done"}}
            })}}
        })},
        {"usage", {{"input_tokens", 4}, {"output_tokens", 3}, {"total_tokens", 7}}}
    };
    wire += sse("response.completed", {{"response", terminal_response}});
    for (char c : wire) parser.on_chunk(std::string_view(&c, 1));
    parser.finish();

    CHECK(sink->text == "all done");
    CHECK(parser.had_text_deltas());
    REQUIRE(parser.accumulated_tool_calls().size() == 2);
    CHECK(parser.accumulated_tool_calls()[0]["function"]["arguments"] == "{\"a\":1}");
    CHECK(parser.accumulated_tool_calls()[1]["function"]["name"] == "second");
    CHECK(parser.final_event()["choices"][0]["message"]["content"] == "all done");
    CHECK(parser.final_event()["choices"][0]["finish_reason"] == "tool_calls");
    CHECK(parser.final_event()["usage"]["total_tokens"] == 7);
}

TEST_CASE("Responses SSE terminal failures and incomplete responses stay structured") {
    OpenAiResponsesStreamParser failed({});
    failed.on_chunk(sse("response.failed", {{"response", {
        {"status", "failed"}, {"error", {{"code", "server_error"}, {"message", "boom"}}}
    }}}));
    failed.finish();
    CHECK(failed.final_event()["error"]["type"] == "server_error");
    CHECK(failed.final_event()["error"]["message"] == "boom");

    OpenAiResponsesStreamParser incomplete({});
    incomplete.on_chunk(sse("response.incomplete", {{"response", {
        {"status", "incomplete"},
        {"output", json::array({{{"type", "message"}, {"content", json::array({
            {{"type", "output_text"}, {"text", "partial"}}
        })}}})}
    }}}));
    incomplete.finish();
    CHECK(incomplete.final_event()["choices"][0]["finish_reason"] == "length");
    CHECK(incomplete.final_event()["choices"][0]["message"]["content"] == "partial");
}

TEST_CASE("ChatGPT model catalogue uses visible slugs and excludes specialized models") {
    const json body = {{"models", json::array({
        {{"slug", "gpt-main"}, {"display_name", "Main"}, {"visibility", "list"},
         {"context_window", 400000}, {"capabilities", {{"image_input", true}, {"reasoning", true}}}},
        {{"slug", "gpt-hidden"}, {"visibility", "hidden"}},
        {{"slug", "gpt-realtime"}, {"visibility", "list"}},
        {{"slug", "gpt-text"}, {"visibility", "list"}, {"input_modalities", {"text", "image"}}}
    })}};
    const auto parsed = OpenAiResponsesCodec::parse_models(body, true);
    REQUIRE(parsed.error.empty());
    REQUIRE(parsed.models.size() == 2);
    CHECK(parsed.models[0].id == "gpt-main");
    CHECK(parsed.models[0].context_length == 400000);
    CHECK(parsed.models[0].supports_vision);
    CHECK(parsed.models[0].supports_reasoning);
    CHECK(parsed.models[1].id == "gpt-text");
    CHECK(parsed.models[1].supports_vision);
}

TEST_CASE("OpenAI providers are built in and force the official endpoint rules") {
    const auto openai = daedalus::ProviderRegistry::plugin_for_name("openai");
    const auto chatgpt = daedalus::ProviderRegistry::plugin_for_name("openai-chatgpt");
    REQUIRE(openai != nullptr);
    REQUIRE(chatgpt != nullptr);
    CHECK(openai->chat_endpoint() == "/v1/responses");
    CHECK(openai->uses_responses_api());
    CHECK_FALSE(openai->requires_streaming());
    CHECK(chatgpt->requires_streaming());
    CHECK(openai->matches("https://api.openai.com"));
}

TEST_CASE("Native Responses forwards an affinity key without requesting retention") {
    auto ctx = context();
    ctx.cache_key = "stable";
    for (bool plan : {false, true}) {
        json payload = json::object();
        OpenAiResponsesCodec::mutate_payload(payload, ctx, plan);
        CHECK(payload.at("prompt_cache_key") == "stable");
        CHECK_FALSE(payload.contains("prompt_cache_retention"));
        CHECK(payload.at("store") == false);
    }
}

TEST_CASE("Missing or invalid cache measurements are not reported as misses") {
    for (const auto& details : json::array({nullptr, json::object(), {{"cached_tokens", nullptr}},
                                           {{"cached_tokens", -1}}, {{"cached_tokens", 12}}})) {
        const auto out = OpenAiResponsesCodec::normalize_response({
            {"usage", {{"input_tokens", 10}, {"input_tokens_details", details}}}});
        CHECK_FALSE(out.at("usage").contains("prompt_tokens_details"));
    }
}
