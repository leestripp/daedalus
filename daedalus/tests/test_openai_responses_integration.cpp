#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "api/LLMClient.h"
#include "core/FileIO.h"
#include "core/utils.h"
#include "daedalus/AgentSink.h"
#include "daedalus/ChatGptCredentials.h"

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {
const char* kTinyPng =
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk"
    "YPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==";

struct Scratch {
    fs::path path;
    explicit Scratch(std::string_view tag) {
        static std::atomic<int> next{0};
        path = fs::temp_directory_path() / ("openai-responses-" + std::string(tag) + "-" +
            std::to_string(next.fetch_add(1)) + "-" + daedalus::random_urlsafe_token(6));
        fs::create_directories(path);
    }
    ~Scratch() { std::error_code ec; fs::remove_all(path, ec); }
};

class SseServer {
public:
    explicit SseServer(bool complete = true) : complete_(complete) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        REQUIRE(::listen(listen_fd_, 4) == 0);
        socklen_t size = sizeof(address);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &size) == 0);
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this] { run(); });
    }
    ~SseServer() {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        if (worker_.joinable()) worker_.join();
    }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }
    std::vector<std::pair<std::string, std::string>> requests() const {
        std::lock_guard lock(mutex_);
        return requests_;
    }
private:
    void run() {
        while (true) {
            const int fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) break;
            std::string request;
            std::size_t content_length = 0;
            char buffer[8192];
            while (true) {
                const auto count = ::recv(fd, buffer, sizeof(buffer), 0);
                if (count <= 0) break;
                request.append(buffer, static_cast<std::size_t>(count));
                const auto end = request.find("\r\n\r\n");
                if (end != std::string::npos) {
                    const auto length = request.find("Content-Length:");
                    if (length != std::string::npos && length < end)
                        content_length = static_cast<std::size_t>(std::stoul(request.substr(length + 15)));
                    if (request.size() >= end + 4 + content_length) break;
                }
            }
            const auto path_start = request.find(' ') + 1;
            const auto path_end = request.find(' ', path_start);
            {
                std::lock_guard lock(mutex_);
                requests_.emplace_back(request.substr(path_start, path_end - path_start), request);
            }
            std::string events =
                "event: response.output_text.delta\n"
                "data: {\"type\":\"response.output_text.delta\",\"delta\":\"hello\"}\n\n";
            if (complete_) {
                json response = {{"id", "resp-1"}, {"model", "gpt-test"}, {"status", "completed"}, {"error", nullptr},
                    {"output", json::array({{{"type", "message"}, {"content", json::array({
                        {{"type", "output_text"}, {"text", "hello"}}})}}})},
                    {"usage", {{"input_tokens", 10}, {"output_tokens", 1}, {"total_tokens", 11}}}};
                const auto count = requests().size();
                if (count <= 2) {
                    response["usage"]["input_tokens_details"]["cached_tokens"] = count == 1 ? 0 : 8;
                }
                events += "event: response.completed\ndata: " +
                    json{{"type", "response.completed"}, {"response", response}}.dump() + "\n\n";
            }
            const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Content-Length: " + std::to_string(events.size()) + "\r\nConnection: close\r\n\r\n" + events;
            ::send(fd, response.data(), response.size(), MSG_NOSIGNAL);
            ::close(fd);
        }
    }
    bool complete_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::thread worker_;
    mutable std::mutex mutex_;
    std::vector<std::pair<std::string, std::string>> requests_;
};

struct ErrorSink : daedalus::AgentSink {
    std::vector<std::string> errors;
    void on_error(daedalus::ErrorKind, std::string_view message, bool) noexcept override {
        errors.emplace_back(message);
    }
};

std::string oauth_reference(const Scratch& scratch) {
    daedalus::ChatGptTokenRecord tokens;
    tokens.client_id = "oaiapp_test";
    tokens.subject = "subject";
    tokens.issuer = "https://auth.openai.com";
    tokens.id_token = "id";
    tokens.access_token = "loopback-access-token";
    tokens.refresh_token = "refresh";
    tokens.scopes = {"chatgpt.tokens.use.direct"};
    tokens.expires_at = std::time(nullptr) + 3600;
    auto account = daedalus::ChatGptCredentials::create_account(scratch.path, tokens, "urn:uuid:test");
    REQUIRE(account);
    return account->reference;
}

AppConfig config(const Scratch& scratch, const SseServer& server) {
    AppConfig cfg;
    cfg.base_url = server.url();
    cfg.chat_endpoint = "/v1/responses";
    cfg.api_key = oauth_reference(scratch);
    cfg.model = "gpt-test";
    cfg.plugin = "openai-chatgpt";
    cfg.target_directory = scratch.path;
    cfg.memory_disabled = true;
    cfg.stream = false; // The ChatGPT plugin must force this on.
    return cfg;
}

} // namespace

TEST_CASE("ChatGPT LLM integration sends final history and image exactly once") {
    Scratch scratch("history");
    const auto png = base64_decode_binary(kTinyPng);
    {
        std::ofstream file(scratch.path / "dot.png", std::ios::binary);
        file.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    }
    SseServer server;
    LLMClient client(config(scratch, server));
    client.set_sink(std::make_shared<daedalus::AgentSink>());
    client.initialize();
    CHECK(client.run_one_turn("what is ![dot](dot.png)?") == AgentState::DONE);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].first == "/v1/responses");
    CHECK(requests[0].second.find("loopback-access-token") != std::string::npos);
    const auto body = json::parse(requests[0].second.substr(requests[0].second.find("\r\n\r\n") + 4));
    CHECK(body["stream"] == true);
    CHECK(body["store"] == false);
    CHECK_FALSE(body.contains("messages"));
    CHECK_FALSE(body.contains("temperature"));
    CHECK_FALSE(body.contains("max_output_tokens"));
    CHECK_FALSE(body.contains("metadata"));
    bool original_user = false;
    bool image_message = false;
    for (const auto& item : body["input"]) {
        if (item.value("role", "") == "user" && item["content"].is_array()) {
            for (const auto& part : item["content"]) {
                if (part.value("type", "") == "input_text" &&
                    part.value("text", "").find("what is ![dot](dot.png)?") != std::string::npos) original_user = true;
                if (part.value("type", "") == "input_image") image_message = true;
            }
        }
    }
    CHECK(original_user);
    CHECK(image_message);
}

TEST_CASE("Interrupted ChatGPT stream errors without non-streaming retry") {
    Scratch scratch("interrupted");
    SseServer server(false);
    auto sink = std::make_shared<ErrorSink>();
    LLMClient client(config(scratch, server));
    client.set_sink(sink);
    client.initialize();
    (void)client.run_one_turn("hello");
    CHECK(server.requests().size() == 1);
    REQUIRE_FALSE(sink->errors.empty());
    CHECK(sink->errors.back().find("does not allow non-streaming fallback") != std::string::npos);
}

TEST_CASE("ChatGPT keeps cache affinity and distinguishes miss, hit and missing usage details") {
    Scratch scratch("affinity");
    SseServer server;
    auto cfg = config(scratch, server);
    cfg.session_id = "private-session";
    LLMClient client(cfg);
    client.set_sink(std::make_shared<daedalus::AgentSink>());
    client.initialize();
    std::string key;
    for (int i = 0; i < 3; ++i) {
        REQUIRE(client.run_one_turn("hello") == AgentState::DONE);
        CHECK(client.cache_reported() == (i < 2));
        CHECK(client.get_cached_tokens() == (i == 1 ? 8 : 0));
        const auto requests = server.requests();
        REQUIRE(requests.size() == static_cast<std::size_t>(i + 1));
        const auto& raw = requests.back().second;
        const auto body = json::parse(raw.substr(raw.find("\r\n\r\n") + 4));
        const auto current = body.at("prompt_cache_key").get<std::string>();
        REQUIRE(current.size() == 43);
        CHECK(current.find(cfg.session_id) == std::string::npos);
        if (i == 0) key = current;
        CHECK(current == key);
    }
}
