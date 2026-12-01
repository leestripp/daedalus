// SPDX-License-Identifier: BSL-1.0
// §VerificationLoop: worker → verifier supervision over one shared stream.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "api/LLMClient.h"
#include "core/BackgroundProcessManager.h"
#include "daedalus/Agent.h"
#include "daedalus/AgentSink.h"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

json text_response(std::string text) {
    return {
        {"id", "chatcmpl-verification"},
        {"object", "chat.completion"},
        {"choices", json::array({{
            {"index", 0},
            {"message", {{"role", "assistant"}, {"content", std::move(text)}}},
            {"finish_reason", "stop"},
        }})},
        {"usage", {{"prompt_tokens", 10}, {"completion_tokens", 5},
                   {"total_tokens", 15}}},
    };
}

json status_response(std::string_view state) {
    return {
        {"id", "chatcmpl-verification"},
        {"object", "chat.completion"},
        {"choices", json::array({{
            {"index", 0},
            {"message", {
                {"role", "assistant"},
                {"content", nullptr},
                {"tool_calls", json::array({{
                    {"id", "call_status"},
                    {"type", "function"},
                    {"function", {
                        {"name", "set_status"},
                        {"arguments", json{{"state", state}}.dump()},
                    }},
                }})},
            }},
            {"finish_reason", "tool_calls"},
        }})},
        {"usage", {{"prompt_tokens", 10}, {"completion_tokens", 5},
                   {"total_tokens", 15}}},
    };
}

json bash_start_response(std::string command, std::string call_id,
                         bool detached = false) {
    return {
        {"id", "chatcmpl-verification"},
        {"object", "chat.completion"},
        {"choices", json::array({{
            {"index", 0},
            {"message", {
                {"role", "assistant"},
                {"content", nullptr},
                {"tool_calls", json::array({{
                    {"id", std::move(call_id)},
                    {"type", "function"},
                    {"function", {
                        {"name", "execute_bash"},
                        {"arguments", json{
                            {"action", "start"},
                            {"command", std::move(command)},
                            {"detached", detached},
                        }.dump()},
                    }},
                }})},
            }},
            {"finish_reason", "tool_calls"},
        }})},
        {"usage", {{"prompt_tokens", 10}, {"completion_tokens", 5},
                   {"total_tokens", 15}}},
    };
}

json bash_sync_response(std::string command, std::string call_id) {
    auto response = bash_start_response(std::move(command), std::move(call_id));
    auto& arguments = response.at("choices").at(0).at("message")
        .at("tool_calls").at(0).at("function").at("arguments");
    arguments = json{{"action", "run"},
                     {"command", json::parse(arguments.get<std::string>())
                         .at("command")}}.dump();
    return response;
}

json bash_stop_response(std::string process_id, std::string call_id) {
    auto response = bash_start_response("unused", std::move(call_id));
    response.at("choices").at(0).at("message").at("tool_calls").at(0)
        .at("function").at("arguments") = json{
            {"action", "stop"}, {"process_id", std::move(process_id)}}.dump();
    return response;
}

class VerificationServer {
public:
    explicit VerificationServer(std::vector<json> responses)
        : responses_(std::move(responses)) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0) throw std::runtime_error("socket() failed");
        int yes = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr),
                   sizeof(addr)) < 0) {
            throw std::runtime_error("bind failed");
        }
        if (::listen(listen_fd_, 4) < 0)
            throw std::runtime_error("listen failed");
        socklen_t len = sizeof(addr);
        ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { loop(); });
    }

    ~VerificationServer() {
        running_.store(false);
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        if (thread_.joinable()) thread_.join();
    }

    std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    std::vector<json> requests() const {
        std::lock_guard lock(requests_mutex_);
        return requests_;
    }

    void replace_response(size_t seq, json response) {
        std::lock_guard lock(requests_mutex_);
        responses_.at(seq) = std::move(response);
    }

    // Runs on the server thread after a request is captured and before its
    // response is sent. Tests use this to inject input at exact role borders.
    std::function<void(size_t)> on_request;

private:
    void loop() {
        while (running_.load()) {
            sockaddr_in caddr{};
            socklen_t clen = sizeof(caddr);
            const int cfd = ::accept(
                listen_fd_, reinterpret_cast<sockaddr*>(&caddr), &clen);
            if (cfd < 0) break;
            handle_one(cfd);
            ::close(cfd);
        }
    }

    void handle_one(int cfd) {
        std::string in;
        char buf[8192];
        size_t content_length = 0;
        size_t body_start = std::string::npos;
        while (true) {
            const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) return;
            in.append(buf, static_cast<size_t>(n));
            body_start = in.find("\r\n\r\n");
            if (body_start != std::string::npos) {
                const auto cl = in.find("Content-Length:");
                if (cl != std::string::npos) {
                    content_length = static_cast<size_t>(
                        std::strtoul(in.c_str() + cl + 15, nullptr, 10));
                }
                break;
            }
        }
        while (in.size() - (body_start + 4) < content_length) {
            const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            in.append(buf, static_cast<size_t>(n));
        }

        size_t seq = 0;
        {
            std::lock_guard lock(requests_mutex_);
            requests_.push_back(json::parse(in.substr(body_start + 4)));
            seq = requests_.size() - 1;
        }

        // An unexpected extra supervisor iteration receives an invalid verdict,
        // which cannot be mistaken for approval and fails the request-count check.
        if (on_request) on_request(seq);

        const json body = seq < responses_.size()
            ? responses_[seq]
            : text_response("unexpected extra request");
        const std::string payload = body.dump();
        const std::string response =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: " + std::to_string(payload.size()) + "\r\n"
            "Connection: close\r\n\r\n" + payload;
        ::send(cfd, response.data(), response.size(), 0);
    }

    std::vector<json> responses_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<bool> running_{true};
    std::thread thread_;
    mutable std::mutex requests_mutex_;
    std::vector<json> requests_;
};

struct ScratchDir {
    fs::path path;
    ScratchDir() {
        path = fs::temp_directory_path()
            / ("daedalus_verification_test_"
               + std::to_string(reinterpret_cast<std::uintptr_t>(this)));
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~ScratchDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

AppConfig make_config(const std::string& base_url, const fs::path& target) {
    AppConfig cfg;
    cfg.base_url = base_url;
    cfg.chat_endpoint = "/v1/chat/completions";
    cfg.api_key = "test-key";
    cfg.model = "test-model";
    cfg.plugin = "openai-compatible";
    cfg.target_directory = target;
    cfg.memory_disabled = true;
    cfg.auto_mode = true;
    cfg.stream = false;
    cfg.verification_enabled = true;
    cfg.max_verification_rounds = 3;
    return cfg;
}

struct ErrorSink : daedalus::AgentSink {
    void on_error(daedalus::ErrorKind, std::string_view message,
                  bool will_retry) noexcept override {
        if (!will_retry) terminal_messages.emplace_back(message);
    }
    void on_assistant_delta(std::string_view text) noexcept override {
        assistant_output += text;
    }
    void on_background_process_completed(
        std::string_view process_id, const json& result) noexcept override {
        background_completions.emplace_back(std::string(process_id), result);
    }
    std::vector<std::string> terminal_messages;
    std::string assistant_output;
    std::vector<std::pair<std::string, json>> background_completions;
};

size_t user_message_count(const json& request) {
    size_t count = 0;
    for (const auto& message : request.at("messages")) {
        if (message.value("role", "") == "user") ++count;
    }
    return count;
}

void check_stable_static_prefix(const std::vector<json>& requests) {
    REQUIRE(!requests.empty());
    for (const auto& request : requests) {
        CHECK(request.at("tools") == requests.front().at("tools"));
        REQUIRE(!request.at("messages").empty());
        CHECK(request.at("messages")[0] == requests.front().at("messages")[0]);
        // Only the real initial instruction uses the human/user role. Agent
        // handoffs ride assistant output plus the trailing system role prompt.
        CHECK(user_message_count(request) == 1);
    }
}

void install_completion_route(LLMClient& client) {
    ToolHandler::set_auto_mode(true);
    ToolHandler::set_background_completion_handler(
        [&client](const BackgroundProcessInfo& info, const ProcessOutput& output) {
            json event{
                {"process_id", info.process_id},
                {"command", info.command},
                {"status", output.signaled || output.exit_code != 0
                    ? "error" : "success"},
                {"exit_code", output.exit_code},
                {"signaled", output.signaled},
                {"signal", output.signal_num},
                {"stdout_tail", output.stdout},
                {"stderr_tail", output.stderr},
            };
            client.submit_steer_message(
                "Background process " + info.process_id
                    + " finished; review its original tool result.",
                "trigger:background-process", info.process_id, event);
        });
}

void clear_completion_route() {
    ToolHandler::set_background_completion_handler({});
    BackgroundProcessManager::get_instance().cleanup_all();
}

bool request_contains(const json& request, std::string_view needle) {
    return request.dump().find(needle) != std::string::npos;
}

json request_tool_content(const json& message) {
    const auto raw = message.at("content").get<std::string>();
    // Provider-bound messages carry the standard [from: tool:...] origin
    // header before the JSON body.
    const auto json_start = raw.find('{');
    REQUIRE(json_start != std::string::npos);
    return json::parse(raw.substr(json_start));
}

struct CompletionRouteGuard {
    CompletionRouteGuard() { clear_completion_route(); }
    ~CompletionRouteGuard() { clear_completion_route(); }
};

} // namespace

TEST_CASE("verification verdict parser accepts only the exact protocol") {
    CHECK(parse_verification_verdict("VERDICT: APPROVED\nLooks good")
          == VerificationVerdict::Approved);
    CHECK(parse_verification_verdict(" \nVERDICT: CHANGES_REQUIRED\r\nFix tests")
          == VerificationVerdict::ChangesRequired);
    CHECK(parse_verification_verdict("approved")
          == VerificationVerdict::Invalid);
    CHECK(parse_verification_verdict("VERDICT: APPROVED eventually")
          == VerificationVerdict::Invalid);
    CHECK(parse_verification_verdict("")
          == VerificationVerdict::Invalid);
}

TEST_CASE("validation can be switched off and on between public Agent turns") {
    VerificationServer server({
        text_response("single-loop first answer"),
        text_response("supervised worker answer"),
        text_response("VERDICT: APPROVED\nInternal only."),
        text_response("single-loop final answer"),
    });
    ScratchDir scratch;
    daedalus::AgentConfig config;
    config.project_root = scratch.path;
    config.daedalus_home = scratch.path / "home";
    config.agent_name = "verification-toggle";
    config.api_host = server.base_url();
    config.api_key = "test-key";
    config.model_name = "test-model";
    config.explicit_model_wins = true;
    config.chat_endpoint = "/v1/chat/completions";
    config.auto_approve = true;
    config.memory_enabled = false;
    config.mcp_enabled = false;
    config.session_auto_flush = false;
    config.stream = false;
    config.verification_enabled = false;
    auto sink = std::make_shared<ErrorSink>();
    daedalus::Agent agent(config, sink);
    agent.initialize();

    agent.submit_user_message("first", {}, "user:test");
    agent.run_one_turn();
    CHECK(server.requests().size() == 1);
    CHECK(!agent.config().verification_enabled);

    agent.set_verification_enabled(true);
    agent.submit_user_message("second", {}, "user:test");
    agent.run_one_turn();
    CHECK(server.requests().size() == 3);
    CHECK(agent.config().verification_enabled);

    agent.set_verification_enabled(false);
    agent.submit_user_message("third", {}, "user:test");
    agent.run_one_turn();
    const auto requests = server.requests();
    REQUIRE(requests.size() == 4);
    CHECK(request_contains(requests[3], "third"));
    CHECK(sink->assistant_output.find("VERDICT:") == std::string::npos);
}

TEST_CASE("worker completion is followed by verifier approval") {
    VerificationServer server({
        text_response("worker completed the implementation"),
        text_response("VERDICT: APPROVED\nVerified the implementation and tests."),
    });
    ScratchDir scratch;
    LLMClient client(make_config(server.base_url(), scratch.path));
    client.initialize();

    CHECK(client.run_one_turn("implement the feature", "user:test")
          == AgentState::DONE);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    check_stable_static_prefix(requests);
    const auto& verification_messages = requests[1].at("messages");
    CHECK(verification_messages.back().at("role") == "system");
    CHECK(verification_messages.back().at("content").get<std::string>().find(
              "Verification Agent") != std::string::npos);
    CHECK(verification_messages.back().at("content").get<std::string>().find(
              "VERDICT: APPROVED") != std::string::npos);
    CHECK(verification_messages.back().at("content").get<std::string>().find(
              "worker owns all") != std::string::npos);
    CHECK(client.get_last_assistant_text().find("Verified the implementation")
          != std::string::npos);
}

TEST_CASE("verifier corrections return to the worker and then re-verify") {
    VerificationServer server({
        text_response("initial worker attempt"),
        text_response("VERDICT: CHANGES_REQUIRED\nAdd the missing edge-case test."),
        text_response("worker added the edge-case test"),
        text_response("VERDICT: APPROVED\nAll checks now pass."),
    });
    ScratchDir scratch;
    LLMClient client(make_config(server.base_url(), scratch.path));
    client.initialize();

    CHECK(client.run_one_turn("implement the feature", "user:test")
          == AgentState::DONE);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 4);
    check_stable_static_prefix(requests);

    const auto& correction_messages = requests[2].at("messages");
    CHECK(correction_messages.back().at("role") == "system");
    CHECK(correction_messages.back().at("content").get<std::string>().find(
              "Worker Agent Resumption") != std::string::npos);
    bool found_verifier_feedback = false;
    for (const auto& message : correction_messages) {
        if (message.value("role", "") == "assistant"
            && message.value("content", "").find("Add the missing edge-case test")
                != std::string::npos) {
            found_verifier_feedback = true;
        }
    }
    CHECK(found_verifier_feedback);
    CHECK(requests[3].at("messages").back().at("content")
              .get<std::string>().find("Verification Agent") != std::string::npos);
}

TEST_CASE("verification round exhaustion stops without approval") {
    VerificationServer server({
        text_response("worker one"),
        text_response("VERDICT: CHANGES_REQUIRED\nFirst correction."),
        text_response("worker two"),
        text_response("VERDICT: CHANGES_REQUIRED\nStill not satisfied."),
    });
    ScratchDir scratch;
    auto config = make_config(server.base_url(), scratch.path);
    config.max_verification_rounds = 2;
    LLMClient client(config);
    auto sink = std::make_shared<ErrorSink>();
    client.set_sink(sink);
    client.initialize();

    CHECK(client.run_one_turn("implement the feature", "user:test")
          == AgentState::CANCELLED);
    CHECK(server.requests().size() == 4);
    REQUIRE(sink->terminal_messages.size() == 1);
    CHECK(sink->terminal_messages.front().find("without verification approval")
          != std::string::npos);
}

TEST_CASE("inner Done status is held until the verifier approves") {
    VerificationServer server({
        status_response("Done"),
        text_response("VERDICT: APPROVED\nVerified."),
    });
    ScratchDir scratch;
    LLMClient client(make_config(server.base_url(), scratch.path));
    std::vector<daedalus::AgentState> states;
    client.set_state_change_callback(
        [&](daedalus::AgentState state) { states.push_back(state); });
    client.initialize();

    CHECK(client.run_one_turn("implement the feature", "user:test")
          == AgentState::DONE);
    CHECK(server.requests().size() == 2);
    REQUIRE(states.size() == 1);
    CHECK(states.front() == daedalus::AgentState::Verifying);
}


TEST_CASE("a user steer submitted during approval stays queued for a worker turn") {
    VerificationServer server({
        text_response("worker completed the implementation"),
        text_response("VERDICT: APPROVED\nInternal approval details."),
        text_response("worker handled the follow-up"),
        text_response("VERDICT: APPROVED\nFollow-up approved."),
    });
    ScratchDir scratch;
    LLMClient client(make_config(server.base_url(), scratch.path));
    auto sink = std::make_shared<ErrorSink>();
    client.set_sink(sink);
    std::atomic<bool> steer_submitted_in_verifier{false};
    server.on_request = [&](size_t seq) {
        if (seq == 1) {
            steer_submitted_in_verifier.store(client.verifier_active());
            client.submit_steer_message("worker-only follow-up", "user:test");
        }
    };
    client.initialize();

    CHECK(client.run_one_turn("implement the feature", "user:test")
          == AgentState::DONE);
    CHECK(steer_submitted_in_verifier.load());
    CHECK(client.pending_steer_count() == 1);
    CHECK(!client.verifier_active());
    auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    CHECK(!request_contains(requests[1], "worker-only follow-up"));
    CHECK(sink->assistant_output.find("worker completed the implementation")
          != std::string::npos);
    CHECK(sink->assistant_output.find("VERDICT:") == std::string::npos);
    CHECK(sink->assistant_output.find("Internal approval details")
          == std::string::npos);

    // This is the host's normal pending-steer drain. It starts a NEW outer
    // turn, whose worker—not the prior verifier—consumes the guidance.
    CHECK(client.run_one_turn("", "user:test") == AgentState::DONE);
    CHECK(client.pending_steer_count() == 0);
    requests = server.requests();
    REQUIRE(requests.size() == 4);
    CHECK(request_contains(requests[2], "worker-only follow-up"));
    CHECK(sink->assistant_output.find("worker handled the follow-up")
          != std::string::npos);
    CHECK(sink->assistant_output.find("VERDICT:") == std::string::npos);
}

TEST_CASE("a user steer submitted during rejection reaches only the correction worker") {
    VerificationServer server({
        text_response("initial worker attempt"),
        text_response("VERDICT: CHANGES_REQUIRED\nAdd the missing test."),
        text_response("worker applied the correction and user guidance"),
        text_response("VERDICT: APPROVED\nApproved internally."),
    });
    ScratchDir scratch;
    LLMClient client(make_config(server.base_url(), scratch.path));
    auto sink = std::make_shared<ErrorSink>();
    client.set_sink(sink);
    server.on_request = [&](size_t seq) {
        if (seq == 1)
            client.submit_steer_message("worker-only correction guidance",
                                        "user:test");
    };
    client.initialize();

    CHECK(client.run_one_turn("implement the feature", "user:test")
          == AgentState::DONE);
    CHECK(client.pending_steer_count() == 0);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 4);
    CHECK(!request_contains(requests[1], "worker-only correction guidance"));
    CHECK(request_contains(requests[2], "worker-only correction guidance"));
    CHECK(sink->assistant_output.find("initial worker attempt")
          != std::string::npos);
    CHECK(sink->assistant_output.find("worker applied the correction")
          != std::string::npos);
    CHECK(sink->assistant_output.find("VERDICT:") == std::string::npos);
    CHECK(sink->assistant_output.find("Add the missing test")
          == std::string::npos);
}

TEST_CASE("synchronous Bash success and failure both drive the next iteration") {
    VerificationServer server({
        bash_sync_response("printf 'sync-complete'", "call_sync"),
        bash_sync_response("printf 'sync-failed'; exit 7", "call_sync_fail"),
        text_response("worker received both completed Bash results"),
        text_response("VERDICT: APPROVED\nSynchronous continuation verified."),
    });
    ScratchDir scratch;
    LLMClient client(make_config(server.base_url(), scratch.path));
    client.initialize();

    // No submit/run call is made between the Bash result and the next request.
    CHECK(client.run_one_turn("run a normal Bash command", "user:test")
          == AgentState::DONE);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 4);
    bool completed_result_seen = false;
    for (const auto& message : requests[1].at("messages")) {
        if (message.value("role", "") == "tool"
            && message.value("tool_call_id", "") == "call_sync") {
            completed_result_seen = true;
            const auto content = request_tool_content(message);
            CHECK(content.at("status") == "success");
            CHECK(content.at("output").get<std::string>().find("sync-complete")
                  != std::string::npos);
        }
    }
    CHECK(completed_result_seen);
    bool failed_result_seen = false;
    for (const auto& message : requests[2].at("messages")) {
        if (message.value("role", "") == "tool"
            && message.value("tool_call_id", "") == "call_sync_fail") {
            failed_result_seen = true;
            const auto content = request_tool_content(message);
            CHECK(content.at("status") == "error");
            CHECK(content.at("exit_code") == 7);
            CHECK(content.at("output").get<std::string>().find("sync-failed")
                  != std::string::npos);
        }
    }
    CHECK(failed_result_seen);
    CHECK(request_contains(requests[3], "Verification Agent"));
}

TEST_CASE("background jobs never suspend completion and finalize their original results") {
    using namespace std::chrono_literals;
    CompletionRouteGuard cleanup_guard;
    VerificationServer server({
        bash_start_response("sleep 0.4; printf 'first-complete'", "call_first"),
        bash_start_response("sleep 0.5; printf 'second-complete'", "call_second"),
        text_response("worker finished without waiting"),
        text_response("VERDICT: APPROVED\nInitial turn approved."),
        text_response("worker consumed both background results"),
        text_response("VERDICT: APPROVED\nBoth final results were consumed."),
    });
    ScratchDir scratch;
    LLMClient client(make_config(server.base_url(), scratch.path));
    client.initialize();
    install_completion_route(client);

    CHECK(client.run_one_turn("run both jobs", "user:test") == AgentState::DONE);
    REQUIRE(server.requests().size() == 4);
    CHECK(!client.verifier_active());
    for (const auto& message : server.requests()[3].at("messages")) {
        if (message.value("role", "") == "tool"
            && (message.value("tool_call_id", "") == "call_first"
                || message.value("tool_call_id", "") == "call_second")) {
            CHECK(request_tool_content(message).at("status") == "background");
        }
    }

    std::this_thread::sleep_for(750ms);
    CHECK(client.pending_steer_count() == 2);
    CHECK(client.run_one_turn("", "trigger:background-process") == AgentState::DONE);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 6);

    // The completion updates the original role=tool messages, not duplicate
    // responses appended at the tail. Output is therefore in its correct place.
    for (const auto& [call_id, output] : {
             std::pair{"call_first", "first-complete"},
             std::pair{"call_second", "second-complete"}}) {
        size_t matching_results = 0;
        for (const auto& message : requests[4].at("messages")) {
            if (message.value("role", "") != "tool"
                || message.value("tool_call_id", "") != call_id) {
                continue;
            }
            ++matching_results;
            const auto content = request_tool_content(message);
            CHECK(content.at("status") == "success");
            CHECK(content.at("stdout_tail").get<std::string>().find(output)
                  != std::string::npos);
        }
        CHECK(matching_results == 1);
    }
    CHECK(requests[5].at("messages").back().at("content")
              .get<std::string>().find("Verification Agent") != std::string::npos);
    CHECK(client.pending_steer_count() == 0);
}

TEST_CASE("explicit background stop finalizes the original result once immediately") {
    CompletionRouteGuard cleanup_guard;
    VerificationServer server({
        bash_start_response("sleep 30", "call_stop_start"),
        bash_stop_response("pending-process-id", "call_stop"),
        text_response("worker observed the stopped original result"),
        text_response("VERDICT: APPROVED\nExplicit stop verified."),
    });
    std::string process_id;
    server.on_request = [&](size_t seq) {
        if (seq != 1) return;
        // The first background start has now executed and its placeholder is
        // in this request. Feed its real generated process ID to the stop call.
        for (const auto& message : server.requests()[1].at("messages")) {
            if (message.value("role", "") == "tool"
                && message.value("tool_call_id", "") == "call_stop_start") {
                process_id = request_tool_content(message).at("process_id");
            }
        }
        if (!process_id.empty()) {
            server.replace_response(1, bash_stop_response(process_id, "call_stop"));
        }
    };
    ScratchDir scratch;
    LLMClient client(make_config(server.base_url(), scratch.path));
    auto sink = std::make_shared<ErrorSink>();
    client.set_sink(sink);
    client.initialize();
    install_completion_route(client);

    CHECK(client.run_one_turn("start then explicitly stop a process", "user:test")
          == AgentState::DONE);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 4);
    REQUIRE(!process_id.empty());
    REQUIRE(sink->background_completions.size() == 1);
    CHECK(sink->background_completions[0].first == process_id);
    CHECK(sink->background_completions[0].second.at("stopped") == true);

    size_t finalized_originals = 0;
    for (const auto& message : requests[2].at("messages")) {
        if (message.value("role", "") != "tool"
            || message.value("tool_call_id", "") != "call_stop_start") {
            continue;
        }
        ++finalized_originals;
        const auto content = request_tool_content(message);
        CHECK(content.at("process_id") == process_id);
        CHECK(content.at("status") == "success");
        CHECK(content.at("stopped") == true);
    }
    CHECK(finalized_originals == 1);
    CHECK(client.pending_steer_count() == 0);
}

TEST_CASE("a fast failed background exit finalizes once and continues with its output") {
    using namespace std::chrono_literals;
    CompletionRouteGuard cleanup_guard;
    VerificationServer server({
        bash_start_response("printf 'fast-failure'; exit 9", "call_fast_fail"),
        status_response("Verifying"),
        text_response("worker consumed the failed background result"),
        text_response("VERDICT: APPROVED\nFailure propagation verified."),
    });
    // Keep the second cycle in flight long enough for the short-lived process
    // to fail. Its completion must be consumed at that cycle's safe boundary.
    server.on_request = [](size_t seq) {
        if (seq == 1) std::this_thread::sleep_for(200ms);
    };
    ScratchDir scratch;
    LLMClient client(make_config(server.base_url(), scratch.path));
    auto sink = std::make_shared<ErrorSink>();
    client.set_sink(sink);
    client.initialize();
    install_completion_route(client);

    CHECK(client.run_one_turn("run a failing background command", "user:test")
          == AgentState::DONE);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 4);
    REQUIRE(sink->background_completions.size() == 1);
    CHECK(sink->background_completions[0].first
          == sink->background_completions[0].second.at("process_id").get<std::string>());
    CHECK(sink->background_completions[0].second.at("status") == "error");
    CHECK(sink->background_completions[0].second.at("exit_code") == 9);

    size_t matching_results = 0;
    for (const auto& message : requests[2].at("messages")) {
        if (message.value("role", "") != "tool"
            || message.value("tool_call_id", "") != "call_fast_fail") {
            continue;
        }
        ++matching_results;
        const auto content = request_tool_content(message);
        CHECK(content.at("status") == "error");
        CHECK(content.at("exit_code") == 9);
        CHECK(content.at("stdout_tail").get<std::string>().find("fast-failure")
              != std::string::npos);
    }
    CHECK(matching_results == 1);
    CHECK(client.pending_steer_count() == 0);
}

TEST_CASE("a verifier background completion starts a fresh worker turn") {
    using namespace std::chrono_literals;
    CompletionRouteGuard cleanup_guard;
    VerificationServer server({
        text_response("worker completed"),
        bash_start_response("sleep 0.4; printf 'verifier-complete'", "call_verify"),
        text_response("VERDICT: APPROVED\nNo wait is required."),
        text_response("worker handled the verifier's completed check"),
        text_response("VERDICT: APPROVED\nCompletion turn approved."),
    });
    ScratchDir scratch;
    LLMClient client(make_config(server.base_url(), scratch.path));
    client.initialize();
    install_completion_route(client);

    CHECK(client.run_one_turn("verify asynchronously", "user:test")
          == AgentState::DONE);
    REQUIRE(server.requests().size() == 3);
    CHECK(!client.verifier_active());
    std::this_thread::sleep_for(650ms);
    REQUIRE(client.pending_steer_count() == 1);

    CHECK(client.run_one_turn("", "trigger:background-process") == AgentState::DONE);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 5);
    CHECK(request_contains(requests[3], "verifier-complete"));
    CHECK(requests[3].at("messages").back().at("role") == "system");
    CHECK(requests[3].at("messages").back().at("content")
              .get<std::string>().find("Verification Agent") == std::string::npos);
    CHECK(requests[4].at("messages").back().at("content")
              .get<std::string>().find("Verification Agent") != std::string::npos);
}

TEST_CASE("public Agent accepts a new Send while a background job is outstanding") {
    CompletionRouteGuard cleanup_guard;
    VerificationServer server({
        bash_start_response("sleep 30", "call_background"),
        text_response("worker completed without waiting"),
        text_response("VERDICT: APPROVED\nInitial turn approved."),
        text_response("worker received the follow-up Send message"),
        text_response("VERDICT: APPROVED\nFollow-up approved."),
    });
    ScratchDir scratch;
    daedalus::AgentConfig config;
    config.project_root = scratch.path;
    config.daedalus_home = scratch.path / "home";
    config.agent_name = "verification-queue";
    config.api_host = server.base_url();
    config.api_key = "test-key";
    config.model_name = "test-model";
    config.explicit_model_wins = true;
    config.chat_endpoint = "/v1/chat/completions";
    config.auto_approve = true;
    config.memory_enabled = false;
    config.mcp_enabled = false;
    config.session_auto_flush = false;
    config.stream = false;
    config.verification_enabled = true;
    auto sink = std::make_shared<ErrorSink>();
    daedalus::Agent agent(config, sink);
    agent.initialize();
    agent.submit_user_message("implement the feature", {}, "user:test");
    agent.run_one_turn();

    REQUIRE(agent.state() == daedalus::AgentState::Done);
    REQUIRE(!agent.verifier_active());
    REQUIRE(server.requests().size() == 3);

    // This used to sit forever behind ChatState::Waiting. It is now an ordinary
    // new worker turn even though the original process is still running.
    agent.submit_user_message("normal Send after background completion", {},
                              "user:test");
    agent.submit_steer_message("interactive follow-up guidance", "user:test");
    agent.run_one_turn();
    CHECK(agent.pending_count() == 0);
    CHECK(agent.pending_steer_count() == 0);
    CHECK(agent.state() == daedalus::AgentState::Done);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 5);
    CHECK(request_contains(requests[3], "normal Send after background completion"));
    CHECK(request_contains(requests[3], "interactive follow-up guidance"));
    CHECK(sink->assistant_output.find("worker received the follow-up Send message")
          != std::string::npos);
    CHECK(sink->assistant_output.find("VERDICT:") == std::string::npos);
}

TEST_CASE("detached long-lived services also complete without waiting") {
    CompletionRouteGuard cleanup_guard;
    VerificationServer server({
        bash_start_response("sleep 30", "call_detached", true),
        text_response("worker left the service running detached"),
        text_response("VERDICT: APPROVED\nDetached service is intentional."),
    });
    ScratchDir scratch;
    LLMClient client(make_config(server.base_url(), scratch.path));
    client.initialize();
    install_completion_route(client);

    CHECK(client.run_one_turn("start the detached service", "user:test")
          == AgentState::DONE);
    CHECK(server.requests().size() == 3);
    CHECK(client.pending_steer_count() == 0);
}
