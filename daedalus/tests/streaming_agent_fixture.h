// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <doctest/doctest.h>
#include <daedalus.h>
#include "http/HttpRequest.h"
#include "http/HttpResponse.h"
#include "http/HttpServer.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace streaming_test {

struct Sink : daedalus::AgentSink {
    std::mutex mutex;
    std::vector<std::string> events;
    std::string answer;
    std::atomic<int> logs{0}, usage_warnings{0};

    void record(const char* event, std::string_view text = {}) {
        std::lock_guard lock(mutex);
        events.emplace_back(event);
        answer.append(text);
    }
    void on_llm_wait_started() noexcept override { record("wait"); }
    void on_llm_response_started() noexcept override { record("response"); }
    void on_llm_request_finished() noexcept override { record("finish"); }
    void on_assistant_delta(std::string_view text) noexcept override { record("delta", text); }
    void on_log(daedalus::LogLevel level, std::string_view message) noexcept override {
        ++logs;
        if (level == daedalus::LogLevel::Warn && message.contains("usage")) ++usage_warnings;
    }
};

enum class Scenario { WithUsage, NullUsage, NoModel };

// §Streaming (2026-12-22) Drive the public Agent and real SSE parser through
// loopback. The final usage-only chunk must not replay the assembled answer.
struct Fixture {
    std::filesystem::path root;
    std::shared_ptr<Sink> sink = std::make_shared<Sink>();
    std::atomic<int> requests{0};
    std::atomic<bool> streamed{false};
    std::unique_ptr<OmniNet::HTTP::Server> server;
    daedalus::AgentStats stats{};
    daedalus::AgentState state{};

    Fixture() {
        auto pattern = (std::filesystem::temp_directory_path() / "daedalus-stream-XXXXXX").string();
        REQUIRE(::mkdtemp(pattern.data()) != nullptr);
        root = pattern;
    }
    ~Fixture() {
        if (server) server->stop();
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    void start_server(Scenario scenario) {
        OmniNet::HTTP::Server::Config config;
        config.address = "127.0.0.1";
        config.port = 0;
        config.workerCount = 2;
        server = std::make_unique<OmniNet::HTTP::Server>(config);
        server->router().post("/v1/chat/completions", [this, scenario](
            const OmniNet::HTTP::Request& req, OmniNet::HTTP::Response& resp) {
            ++requests;
            auto body = nlohmann::json::parse(req.bodyAsString(), nullptr, false);
            streamed = body.is_object() && body["stream"] == true;
            resp.setStatus(OmniNet::HTTP::StatusCode::OK);
            resp.setContentType("text/event-stream");
            std::string events =
                R"(data: {"choices":[{"index":0,"delta":{"role":"assistant","content":"QQ7"}}]})" "\n\n"
                R"(data: {"choices":[{"index":0,"delta":{"content":"Z91"},"finish_reason":"stop"}]})" "\n\n";
            events += scenario == Scenario::NullUsage
                ? R"(data: {"choices":[],"usage":null})"
                : R"(data: {"choices":[],"usage":{"prompt_tokens":31,"completion_tokens":2,"total_tokens":33}})";
            resp.setBody(events + "\n\ndata: [DONE]\n\n");
        });
        server->startAsync();
        for (int i = 0; i < 200 && !server->boundPort(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        REQUIRE(server->boundPort() != 0);
    }

    void run(Scenario scenario = Scenario::WithUsage) {
        daedalus::AgentConfig cfg;
        cfg.project_root = root;
        cfg.daedalus_home = root / "home";
        cfg.mcp_enabled = false;
        cfg.memory_enabled = false;
        cfg.session_auto_flush = false;
        cfg.explicit_model_wins = true;
        cfg.stream = true;
        if (scenario != Scenario::NoModel) {
            start_server(scenario);
            cfg.api_host = "http://127.0.0.1:" + std::to_string(server->boundPort());
            cfg.api_key = "fixture";
            cfg.model_name = "test-model";
            cfg.chat_endpoint = "/v1/chat/completions";
        }
        daedalus::Agent agent(cfg, sink);
        agent.initialize();
        agent.submit_user_message("hello");
        agent.run_one_turn();
        state = agent.state();
        stats = agent.stats();
        agent.shutdown();
        if (scenario != Scenario::NoModel) {
            CHECK(requests.load() == 1);
            CHECK(streamed.load());
            CHECK(state == daedalus::AgentState::Done);
        }
    }
};

} // namespace streaming_test
