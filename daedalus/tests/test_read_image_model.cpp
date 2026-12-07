#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <daedalus.h>

#include "api/LLMClient.h"
#include "api/ReadImageModelClient.h"
#include "daedalus/ProviderPlugin.h"
#include "daedalus/ProviderRegistry.h"

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace std::chrono_literals;

namespace {

constexpr const char* kTinyPngB64 =
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk"
    "YPhfDwAChwGA60e6kgAAAABJRU5ErkJggg==";
constexpr const char* kImageDataUri =
    "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJ";

struct ScratchDir {
    fs::path path;
    explicit ScratchDir(std::string_view tag) {
        static std::atomic<unsigned> sequence{0};
        path = fs::temp_directory_path()
            / ("daedalus_read_image_model_" + std::string(tag) + "_"
               + std::to_string(sequence.fetch_add(1)) + "_"
               + std::to_string(
                   std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(path);
    }
    ~ScratchDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct CapturedRequest {
    std::string headers;
    std::string body;
};

class CaptureServer {
public:
    CaptureServer() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        int yes = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address),
                       sizeof(address)) == 0);
        REQUIRE(::listen(listen_fd_, 8) == 0);
        socklen_t size = sizeof(address);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address),
                              &size) == 0);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { run(); });
    }

    ~CaptureServer() {
        release_response();
        running_ = false;
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        if (thread_.joinable()) thread_.join();
    }

    void add_response(long status, json body) {
        std::lock_guard lock(mutex_);
        replies_.push_back({status, body.dump()});
    }

    void hold_first_response() { hold_first_ = true; }

    void release_response() {
        {
            std::lock_guard lock(gate_mutex_);
            released_ = true;
        }
        gate_cv_.notify_all();
    }

    bool wait_for_request() {
        std::unique_lock lock(gate_mutex_);
        return gate_cv_.wait_for(lock, 5s, [this] { return request_seen_; });
    }

    [[nodiscard]] std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    [[nodiscard]] std::vector<CapturedRequest> requests() const {
        std::lock_guard lock(mutex_);
        return requests_;
    }

private:
    struct Reply {
        long status;
        std::string body;
    };

    static std::size_t content_length(const std::string& headers) {
        std::string lower = headers;
        std::ranges::transform(lower, lower.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        const auto position = lower.find("content-length:");
        if (position == std::string::npos) return 0;
        return static_cast<std::size_t>(
            std::strtoull(lower.c_str() + position + 15, nullptr, 10));
    }

    static void send_all(int fd, const std::string& data) {
        std::size_t sent = 0;
        while (sent < data.size()) {
            const auto count = ::send(fd, data.data() + sent, data.size() - sent,
                                      MSG_NOSIGNAL);
            if (count <= 0) return;
            sent += static_cast<std::size_t>(count);
        }
    }

    void run() {
        while (running_) {
            const int fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) break;
            handle(fd);
            ::close(fd);
        }
    }

    void handle(int fd) {
        std::string input;
        char buffer[16384];
        std::size_t body_start = std::string::npos;
        std::size_t expected = 0;
        while (body_start == std::string::npos) {
            const auto count = ::recv(fd, buffer, sizeof(buffer), 0);
            if (count <= 0) return;
            input.append(buffer, static_cast<std::size_t>(count));
            body_start = input.find("\r\n\r\n");
            if (body_start != std::string::npos) {
                expected = content_length(input.substr(0, body_start));
            }
        }
        while (input.size() - (body_start + 4) < expected) {
            const auto count = ::recv(fd, buffer, sizeof(buffer), 0);
            if (count <= 0) return;
            input.append(buffer, static_cast<std::size_t>(count));
        }

        CapturedRequest request{
            input.substr(0, body_start),
            input.substr(body_start + 4, expected),
        };
        std::size_t sequence = 0;
        {
            std::lock_guard lock(mutex_);
            requests_.push_back(std::move(request));
            sequence = requests_.size() - 1;
        }
        {
            std::lock_guard lock(gate_mutex_);
            request_seen_ = true;
        }
        gate_cv_.notify_all();

        if (hold_first_ && sequence == 0) {
            std::unique_lock lock(gate_mutex_);
            gate_cv_.wait(lock, [this] { return released_; });
        }

        Reply reply{200, json{{"choices", json::array({
            {{"index", 0},
             {"message", {{"role", "assistant"}, {"content", "ok"}}},
             {"finish_reason", "stop"}}
        })}}.dump()};
        {
            std::lock_guard lock(mutex_);
            if (!replies_.empty()) {
                reply = replies_[std::min(sequence, replies_.size() - 1)];
            }
        }
        const std::string response =
            "HTTP/1.1 " + std::to_string(reply.status) + " Reply\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: " + std::to_string(reply.body.size()) + "\r\n"
            "Connection: close\r\n\r\n" + reply.body;
        send_all(fd, response);
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<bool> running_{true};
    std::atomic<bool> hold_first_{false};
    std::thread thread_;
    mutable std::mutex mutex_;
    std::vector<CapturedRequest> requests_;
    std::vector<Reply> replies_;
    std::mutex gate_mutex_;
    std::condition_variable gate_cv_;
    bool request_seen_ = false;
    bool released_ = false;
};

void add_provider(daedalus::SettingsStore& store, const std::string& name,
                  const std::string& host) {
    daedalus::ProviderConfig provider;
    provider.name = name;
    provider.host = host;
    provider.api_key = name + "-secret";
    provider.chat_endpoint = "/v1/chat/completions";
    provider.discovery_endpoint = "/v1/models";
    provider.timeout_seconds = 5;
    provider.plugin = "openai-compatible";
    store.upsert_provider(provider);
}

void add_model(daedalus::SettingsStore& store, const std::string& name,
               const std::string& provider, const std::string& model_id) {
    daedalus::ModelConfig model;
    model.name = name;
    model.provider = provider;
    model.model_id = model_id;
    model.max_context_size = 32768;
    store.upsert_model(model);
}

json success_response(std::string text = "A one-pixel PNG. No defects are apparent.") {
    return {
        {"id", "vision-response"},
        {"choices", json::array({{
            {"index", 0},
            {"message", {{"role", "assistant"}, {"content", std::move(text)}}},
            {"finish_reason", "stop"},
        }})},
        {"usage", {{"prompt_tokens", 11}, {"completion_tokens", 7}, {"total_tokens", 18}}},
    };
}

json tool_result() {
    return {
        {"status", "ok"},
        {"path", "dot.png"},
        {"prompt", "Transcribe the label and identify any layout defects."},
        {"data_uri", kImageDataUri},
    };
}

daedalus::ReadImageMainModel main_identity(
    std::string provider = "text-provider",
    std::string name = "text",
    std::string id = "text-id") {
    return {.provider = std::move(provider), .model_name = std::move(name),
            .model_id = std::move(id), .user_agent = "read-image-test"};
}

class OneShotProbePlugin : public daedalus::ProviderPlugin {
public:
    std::string name() const override { return "read-image-test-plugin"; }
    std::string default_base_url() const override { return "http://127.0.0.1"; }
    void mutate_chat_payload(json& payload,
                             const daedalus::ProviderChatContext& context) const override {
        daedalus::ProviderPlugin::mutate_chat_payload(payload, context);
        payload["isolated_one_shot"] = context.one_shot;
        payload["selected_model_name"] = context.model_name;
    }
};

void write_tiny_png(const fs::path& path) {
    // Decode the known 1x1 PNG fixture locally.
    const std::string chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<unsigned char> bytes;
    int value = 0;
    int bits = -8;
    for (unsigned char c : std::string(kTinyPngB64)) {
        if (c == '=') break;
        const auto position = chars.find(static_cast<char>(c));
        if (position == std::string::npos) continue;
        value = (value << 6) + static_cast<int>(position);
        bits += 6;
        if (bits >= 0) {
            bytes.push_back(static_cast<unsigned char>((value >> bits) & 0xff));
            bits -= 8;
        }
    }
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
}

struct QuietSink : daedalus::AgentSink {};

} // namespace

TEST_CASE("read_image selection is validated, persistent, and cleaned on deletion") {
    ScratchDir scratch("settings");
    auto store = daedalus::SettingsStore::for_home(scratch.path);
    add_provider(store, "text-provider", "http://127.0.0.1:1");
    add_provider(store, "vision-provider", "http://127.0.0.1:2");
    add_model(store, "text", "text-provider", "text-id");
    add_model(store, "vision", "vision-provider", "vision-id");

    CHECK(store.get_read_image_model_selection().empty());
    CHECK_FALSE(store.resolve_read_image_model().has_value());
    CHECK(store.get_read_image_thinking_level() == daedalus::ThinkingLevel::Default);
    store.set_string("thinking_level", "max");
    store.set_read_image_thinking_level(daedalus::ThinkingLevel::High);
    CHECK(store.get_read_image_thinking_level() == daedalus::ThinkingLevel::High);
    CHECK(store.get_string("read_image_thinking_level", "") == "high");
    CHECK(store.get_string("thinking_level", "") == "max");
    store.set_string("read_image_thinking_level", "not-a-level");
    CHECK(store.get_read_image_thinking_level() == daedalus::ThinkingLevel::Default);
    CHECK_THROWS_AS(store.set_read_image_thinking_level(
                        static_cast<daedalus::ThinkingLevel>(255)),
                    const std::invalid_argument&);
    store.set_read_image_thinking_level(daedalus::ThinkingLevel::Default);
    CHECK_THROWS_AS(store.set_read_image_model_selection("vision-provider", ""),
                    const std::invalid_argument&);
    CHECK_THROWS_AS(store.set_read_image_model_selection("text-provider", "vision"),
                    const std::invalid_argument&);
    CHECK_THROWS_AS(store.set_read_image_model_selection("vision-provider", "missing"),
                    const std::invalid_argument&);

    store.set_default_model_name("text");
    store.set_read_image_model_selection("vision-provider", "vision");
    const auto selection = store.get_read_image_model_selection();
    CHECK(selection.provider == "vision-provider");
    CHECK(selection.model_name == "vision");
    CHECK(store.get_default_model_name() == "text");
    REQUIRE(store.resolve_read_image_model().has_value());
    CHECK(store.resolve_read_image_model()->model_id == "vision-id");

    // Editing a model's provider updates both halves of the selected pair.
    add_model(store, "vision", "text-provider", "vision-id");
    CHECK(store.get_read_image_model_selection().provider == "text-provider");

    store.delete_model("vision");
    CHECK(store.get_read_image_model_selection().empty());
    store.set_read_image_model_selection("text-provider", "text");
    store.delete_provider("text-provider");
    CHECK(store.get_read_image_model_selection().empty());

    store.clear_read_image_model_selection();
    CHECK(store.get_string("read_image_provider", "missing").empty());
    CHECK(store.get_string("read_image_model_name", "missing").empty());
}

TEST_CASE("empty and identical read_image pairs preserve the legacy result") {
    ScratchDir scratch("legacy");
    auto store = daedalus::SettingsStore::for_home(scratch.path);
    add_provider(store, "text-provider", "http://127.0.0.1:1");
    add_model(store, "text", "text-provider", "shared-id");
    add_model(store, "alias", "text-provider", "shared-id");

    const auto original = tool_result();
    CHECK(daedalus::process_read_image_result(&store, main_identity(), original)
          == original);

    // Same provider and wire model id is legacy even through a renamed alias.
    store.set_read_image_model_selection("text-provider", "alias");
    CHECK(daedalus::process_read_image_result(&store, main_identity(
              "text-provider", "text", "shared-id"), original) == original);
}

TEST_CASE("different read_image model receives only an isolated multimodal request") {
    ScratchDir scratch("dedicated");
    CaptureServer server;
    server.add_response(200, success_response());
    auto store = daedalus::SettingsStore::for_home(scratch.path);
    add_provider(store, "text-provider", "http://127.0.0.1:1");
    add_provider(store, "vision-provider", server.base_url());
    add_model(store, "text", "text-provider", "text-id");
    add_model(store, "vision", "vision-provider", "vision-id");
    store.set_read_image_model_selection("vision-provider", "vision");

    daedalus::ProviderRegistry::register_plugin(std::make_shared<OneShotProbePlugin>());
    auto provider = store.get_provider("vision-provider");
    REQUIRE(provider.has_value());
    provider->plugin = "read-image-test-plugin";
    store.upsert_provider(*provider);

    std::string progress;
    const auto result = daedalus::process_read_image_result(
        &store, main_identity(), tool_result(), {},
        [&](std::string_view message) { progress = message; });

    CHECK(result.value("status", "") == "ok");
    CHECK(result.value("description", "").find("one-pixel") != std::string::npos);
    CHECK(result.value("read_image_provider", "") == "vision-provider");
    CHECK(result.value("read_image_model", "") == "vision-id");
    CHECK(result.value("read_image_route", "") == "dedicated");
    CHECK(result["read_image_usage"]["total_tokens"] == 18);
    CHECK(result.value("image_data_removed", false));
    CHECK_FALSE(result.contains("data_uri"));
    CHECK(progress.find("vision-provider") != std::string::npos);
    CHECK(result.dump().find(kImageDataUri) == std::string::npos);

    const auto requests = server.requests();
    REQUIRE(requests.size() == 1);
    INFO(requests[0].headers);
    std::string headers_lower = requests[0].headers;
    std::ranges::transform(headers_lower, headers_lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    CHECK(headers_lower.find("authorization: bearer vision-provider-secret")
          != std::string::npos);
    const auto payload = json::parse(requests[0].body);
    CHECK(payload["model"] == "vision-id");
    CHECK(payload["stream"] == false);
    CHECK(payload["isolated_one_shot"] == true);
    CHECK(payload["selected_model_name"] == "vision");
    CHECK_FALSE(payload.contains("tools"));
    REQUIRE(payload["messages"].size() == 2);
    CHECK(payload["messages"][0]["role"] == "system");
    const std::string instructions = payload["messages"][0]["content"];
    CHECK(instructions.find("entire image") != std::string::npos);
    CHECK(instructions.find("Transcribe") != std::string::npos);
    CHECK(instructions.find("visual/layout defects") != std::string::npos);
    CHECK(instructions.find("If none are apparent") != std::string::npos);
    const auto& content = payload["messages"][1]["content"];
    REQUIRE(content.size() == 2);
    CHECK(content[0]["text"] == tool_result()["prompt"]);
    CHECK(content[1]["image_url"]["url"] == kImageDataUri);
    CHECK(requests[0].body.find("main conversation") == std::string::npos);
}

TEST_CASE("dedicated read_image thinking reaches Moonshot independently") {
    ScratchDir scratch("moonshot-thinking");
    CaptureServer server;
    server.add_response(200, success_response("High-effort image description."));
    server.add_response(200, success_response("Default image description."));
    auto store = daedalus::SettingsStore::for_home(scratch.path);
    add_provider(store, "text-provider", "http://127.0.0.1:1");
    add_provider(store, "vision-provider", server.base_url());
    auto provider = store.get_provider("vision-provider");
    REQUIRE(provider.has_value());
    provider->plugin = "moonshot";
    store.upsert_provider(*provider);
    add_model(store, "text", "text-provider", "text-id");
    add_model(store, "vision", "vision-provider", "kimi-k3");
    store.set_read_image_model_selection("vision-provider", "vision");
    store.set_string("thinking_level", "max");
    store.set_read_image_thinking_level(daedalus::ThinkingLevel::High);

    const auto levels = store.supported_thinking_levels_for_model("vision");
    CHECK(levels == std::vector<daedalus::ThinkingLevel>({
        daedalus::ThinkingLevel::Low,
        daedalus::ThinkingLevel::High,
        daedalus::ThinkingLevel::Max}));
    const auto high = daedalus::process_read_image_result(
        &store, main_identity(), tool_result());
    CHECK(high.value("status", "") == "ok");
    REQUIRE(server.requests().size() == 1);
    const auto high_payload = json::parse(server.requests()[0].body);
    CHECK(high_payload["reasoning_effort"] == "high");
    CHECK_FALSE(high_payload.contains("thinking"));
    CHECK(store.get_string("thinking_level", "") == "max");

    // Default preserves the previous one-shot minimum instead of silently
    // opting into K3's expensive server default.
    store.set_read_image_thinking_level(daedalus::ThinkingLevel::Default);
    const auto fallback = daedalus::process_read_image_result(
        &store, main_identity(), tool_result());
    CHECK(fallback.value("status", "") == "ok");
    REQUIRE(server.requests().size() == 2);
    const auto default_payload = json::parse(server.requests()[1].body);
    CHECK(default_payload["reasoning_effort"] == "low");
}

TEST_CASE("different model on the same provider also takes the isolated route") {
    ScratchDir scratch("same-provider");
    CaptureServer server;
    server.add_response(200, success_response("Dedicated same-provider result."));
    auto store = daedalus::SettingsStore::for_home(scratch.path);
    add_provider(store, "shared-provider", server.base_url());
    add_model(store, "text", "shared-provider", "text-id");
    add_model(store, "vision", "shared-provider", "vision-id");
    store.set_read_image_model_selection("shared-provider", "vision");

    const auto result = daedalus::process_read_image_result(
        &store, main_identity("shared-provider", "text", "text-id"), tool_result());
    CHECK(result.value("description", "") == "Dedicated same-provider result.");
    CHECK_FALSE(result.contains("data_uri"));
    REQUIRE(server.requests().size() == 1);
    CHECK(json::parse(server.requests()[0].body)["model"] == "vision-id");
}

TEST_CASE("dedicated failures and stale selections never expose image data") {
    ScratchDir scratch("errors");
    CaptureServer server;
    server.add_response(503, json{{"error", {{"message", "vision temporarily unavailable"}}}});
    auto store = daedalus::SettingsStore::for_home(scratch.path);
    add_provider(store, "text-provider", "http://127.0.0.1:1");
    add_provider(store, "vision-provider", server.base_url());
    add_model(store, "text", "text-provider", "text-id");
    add_model(store, "vision", "vision-provider", "vision-id");
    store.set_read_image_model_selection("vision-provider", "vision");

    const auto failed = daedalus::process_read_image_result(
        &store, main_identity(), tool_result());
    CHECK(failed.value("status", "") == "error");
    CHECK(failed.value("message", "").find("503") != std::string::npos);
    CHECK(failed.value("message", "").find("vision temporarily unavailable")
          != std::string::npos);
    CHECK(failed.value("message", "").find("not sent to the main model")
          != std::string::npos);
    CHECK_FALSE(failed.contains("data_uri"));

    store.set_string("read_image_model_name", "deleted-model");
    const auto stale = daedalus::process_read_image_result(
        &store, main_identity(), tool_result());
    CHECK(stale.value("status", "") == "error");
    CHECK(stale.value("message", "").find("stale or invalid") != std::string::npos);
    CHECK_FALSE(stale.contains("data_uri"));
    CHECK(server.requests().size() == 1); // stale configuration made no request
}

TEST_CASE("dedicated response limit rejects oversized bodies without fallback") {
    ScratchDir scratch("bounded");
    CaptureServer server;
    server.add_response(200, success_response(std::string(4096, 'x')));
    auto store = daedalus::SettingsStore::for_home(scratch.path);
    add_provider(store, "vision-provider", server.base_url());
    add_model(store, "vision", "vision-provider", "vision-id");
    store.set_read_image_model_selection("vision-provider", "vision");
    store.set_max_response_size(256);

    const auto result = daedalus::process_read_image_result(
        &store, main_identity(), tool_result());
    CHECK(result.value("status", "") == "error");
    CHECK(result.value("message", "").find("256 byte limit") != std::string::npos);
    CHECK_FALSE(result.contains("data_uri"));
}

TEST_CASE("dedicated HTTP request propagates cancellation") {
    ScratchDir scratch("cancel");
    CaptureServer server;
    server.add_response(200, success_response());
    server.hold_first_response();
    auto store = daedalus::SettingsStore::for_home(scratch.path);
    add_provider(store, "vision-provider", server.base_url());
    add_model(store, "vision", "vision-provider", "vision-id");
    store.set_read_image_model_selection("vision-provider", "vision");

    std::stop_source stop;
    auto future = std::async(std::launch::async, [&] {
        return daedalus::process_read_image_result(
            &store, main_identity(), tool_result(), stop.get_token());
    });
    REQUIRE(server.wait_for_request());
    stop.request_stop();
    const auto status = future.wait_for(5s);
    server.release_response();
    REQUIRE(status == std::future_status::ready);
    const auto result = future.get();
    CHECK(result.value("status", "") == "error");
    CHECK(result.value("message", "").find("cancelled") != std::string::npos);
    CHECK_FALSE(result.contains("data_uri"));
}

TEST_CASE("Agent::execute_tool read_image obeys the dedicated selection") {
    ScratchDir scratch("direct-agent");
    CaptureServer vision;
    vision.add_response(200, success_response("Direct API vision description."));
    const auto home = scratch.path / "home";
    const auto project = scratch.path / "project";
    fs::create_directories(project);
    write_tiny_png(project / "dot.png");

    auto store = daedalus::SettingsStore::for_home(home);
    add_provider(store, "text-provider", "http://127.0.0.1:1");
    add_provider(store, "vision-provider", vision.base_url());
    add_model(store, "text", "text-provider", "text-id");
    add_model(store, "vision", "vision-provider", "vision-id");
    store.set_default_model_name("text");
    store.set_read_image_model_selection("vision-provider", "vision");

    daedalus::AgentConfig config;
    config.daedalus_home = home;
    config.project_root = project;
    config.mcp_enabled = false;
    config.memory_enabled = false;
    config.session_id = "read-image-direct-test";
    daedalus::Agent agent(config, std::make_shared<QuietSink>());
    const auto result = agent.execute_tool("read_image", {
        {"path", "dot.png"},
        {"prompt", "What does this direct-call image contain?"},
    });
    CHECK(result.value("status", "") == "success");
    CHECK(result.value("description", "") == "Direct API vision description.");
    CHECK(result.value("read_image_route", "") == "dedicated");
    CHECK_FALSE(result.contains("data_uri"));
    agent.shutdown();

    REQUIRE(vision.requests().size() == 1);
    const auto payload = json::parse(vision.requests()[0].body);
    CHECK(payload["messages"][1]["content"][0]["text"]
          == "What does this direct-call image contain?");
}

TEST_CASE("normal agent loop sends only the dedicated description back to text model") {
    ScratchDir scratch("agent-loop");
    CaptureServer text_server;
    CaptureServer vision_server;
    const auto project = scratch.path / "project";
    const auto home = scratch.path / "home";
    fs::create_directories(project);
    write_tiny_png(project / "dot.png");

    json first = success_response();
    first["choices"][0]["message"]["content"] = nullptr;
    first["choices"][0]["message"]["tool_calls"] = json::array({{
        {"id", "call_read_image"},
        {"type", "function"},
        {"function", {
            {"name", "read_image"},
            {"arguments", json{
                {"path", "dot.png"},
                {"prompt", "Inspect this for visible errors."},
            }.dump()},
        }},
    }});
    first["choices"][0]["finish_reason"] = "tool_calls";
    text_server.add_response(200, first);
    text_server.add_response(200, success_response("Text model finished."));
    vision_server.add_response(200, success_response(
        "The label reads OK. No visual defects are apparent."));

    auto store = daedalus::SettingsStore::for_home(home);
    add_provider(store, "text-provider", text_server.base_url());
    add_provider(store, "vision-provider", vision_server.base_url());
    add_model(store, "text", "text-provider", "text-id");
    add_model(store, "vision", "vision-provider", "vision-id");
    store.set_default_model_name("text");
    store.set_read_image_model_selection("vision-provider", "vision");

    AppConfig config;
    config.base_url = text_server.base_url();
    config.api_key = "text-provider-secret";
    config.model = "text-id";
    config.model_name = "text";
    config.provider = "text-provider";
    config.plugin = "openai-compatible";
    config.chat_endpoint = "/v1/chat/completions";
    config.target_directory = project;
    config.memory_disabled = true;
    config.stream = false;

    LLMClient client(config, &store);
    client.set_sink(std::make_shared<QuietSink>());
    client.initialize();
    CHECK(client.run_one_turn("Read dot.png with the image tool.") == AgentState::DONE);
    client.cleanup();

    REQUIRE(vision_server.requests().size() == 1);
    const auto vision_payload = json::parse(vision_server.requests()[0].body);
    CHECK(vision_payload["model"] == "vision-id");
    CHECK(vision_payload["messages"].size() == 2);

    const auto text_requests = text_server.requests();
    REQUIRE(text_requests.size() == 2);
    const auto follow_up = json::parse(text_requests[1].body);
    CHECK(follow_up["model"] == "text-id");
    CHECK(text_requests[1].body.find("The label reads OK") != std::string::npos);
    CHECK(text_requests[1].body.find("data:image/png;base64,") == std::string::npos);
    CHECK(text_requests[1].body.find("image_url") == std::string::npos);

    bool found_textual_tool_result = false;
    for (const auto& message : follow_up["messages"]) {
        if (message.value("role", "") != "tool") continue;
        const auto& wire_content = message["content"].get_ref<const std::string&>();
        const auto separator = wire_content.find("\n\n");
        REQUIRE(separator != std::string::npos);
        const auto content = json::parse(wire_content.substr(separator + 2));
        if (content.value("description", "").find("The label reads OK") == 0) {
            found_textual_tool_result = true;
            CHECK_FALSE(content.contains("data_uri"));
        }
    }
    CHECK(found_textual_tool_result);
}


TEST_CASE("same model id on a different provider still takes the isolated route") {
    ScratchDir scratch("different-provider-same-id");
    CaptureServer server;
    server.add_response(200, success_response("Other provider handled the image."));
    auto store = daedalus::SettingsStore::for_home(scratch.path);
    add_provider(store, "text-provider", "http://127.0.0.1:1");
    add_provider(store, "vision-provider", server.base_url());
    add_model(store, "text", "text-provider", "shared-id");
    add_model(store, "vision", "vision-provider", "shared-id");
    store.set_read_image_model_selection("vision-provider", "vision");

    const auto result = daedalus::process_read_image_result(
        &store, main_identity("text-provider", "text", "shared-id"), tool_result());
    CHECK(result.value("description", "") == "Other provider handled the image.");
    CHECK_FALSE(result.contains("data_uri"));
    REQUIRE(server.requests().size() == 1);
    CHECK(json::parse(server.requests()[0].body)["model"] == "shared-id");
}

TEST_CASE("normal agent loop without an override retains legacy image attachment") {
    ScratchDir scratch("legacy-agent-loop");
    CaptureServer text_server;
    const auto project = scratch.path / "project";
    const auto home = scratch.path / "home";
    fs::create_directories(project);
    write_tiny_png(project / "dot.png");

    json first = success_response();
    first["choices"][0]["message"]["content"] = nullptr;
    first["choices"][0]["message"]["tool_calls"] = json::array({{
        {"id", "call_legacy_read_image"},
        {"type", "function"},
        {"function", {
            {"name", "read_image"},
            {"arguments", json{{"path", "dot.png"}, {"prompt", "Legacy question"}}.dump()},
        }},
    }});
    first["choices"][0]["finish_reason"] = "tool_calls";
    text_server.add_response(200, first);
    text_server.add_response(200, success_response("Legacy text model finished."));

    auto store = daedalus::SettingsStore::for_home(home);
    add_provider(store, "text-provider", text_server.base_url());
    add_model(store, "text", "text-provider", "text-id");
    store.set_default_model_name("text");

    AppConfig config;
    config.base_url = text_server.base_url();
    config.api_key = "text-provider-secret";
    config.model = "text-id";
    config.model_name = "text";
    config.provider = "text-provider";
    config.plugin = "openai-compatible";
    config.chat_endpoint = "/v1/chat/completions";
    config.target_directory = project;
    config.memory_disabled = true;
    config.stream = false;

    LLMClient client(config, &store);
    client.set_sink(std::make_shared<QuietSink>());
    client.initialize();
    CHECK(client.run_one_turn("Read dot.png with the legacy image flow.") == AgentState::DONE);
    client.cleanup();

    const auto requests = text_server.requests();
    REQUIRE(requests.size() == 2);
    const auto follow_up = json::parse(requests[1].body);
    bool found_image = false;
    for (const auto& message : follow_up["messages"]) {
        if (message.value("role", "") != "user" || !message["content"].is_array()) continue;
        for (const auto& part : message["content"]) {
            if (part.value("type", "") == "image_url"
                && part["image_url"].value("url", "").starts_with("data:image/png;base64,")) {
                found_image = true;
            }
        }
    }
    CHECK(found_image);
}
