// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace daedalus {

inline constexpr std::string_view kChatGptResource = "https://api.openai.com/v1";

struct ChatGptOAuthEndpoints {
    std::string authorization = "https://auth.openai.com/api/accounts/authorize";
    std::string token = "https://auth.openai.com/api/accounts/oauth/token";
    std::string jwks = "https://auth.openai.com/.well-known/jwks.json";
    std::string revoke = "https://auth.openai.com/api/accounts/oauth/revoke";
    std::string issuer = "https://auth.openai.com";
};

struct ChatGptTokenRecord {
    std::string client_id;
    std::string subject;
    std::string email;
    std::string issuer;
    std::string id_token;
    std::string access_token;
    std::string refresh_token;
    std::string token_type = "Bearer";
    std::vector<std::string> scopes;
    std::int64_t expires_at = 0;
    std::int64_t earliest_refresh_at = 0;
};

struct ChatGptSignInRequest {
    std::string client_id; // Empty means first-time dynamic registration.
    std::string host_id;
    std::string agent_name = "MonkeyByte";
    std::string id_token_hint;
    std::string login_hint;
    std::string expected_subject; // Required when reauthorizing a saved account.
};

struct ChatGptOAuthResult {
    std::optional<ChatGptTokenRecord> tokens;
    std::string error;
};

std::string random_urlsafe_token(std::size_t byte_count = 32);
std::string random_uuid_urn();
std::string pkce_s256_challenge(std::string_view verifier);
std::string oauth_form_encode(const std::vector<std::pair<std::string, std::string>>& fields);

std::expected<nlohmann::json, std::string> validate_chatgpt_id_token(
    std::string_view id_token, std::string_view expected_client_id,
    std::string_view expected_nonce, std::string_view jwks_json,
    std::string_view expected_issuer = "https://auth.openai.com",
    std::int64_t now_unix = 0);

std::expected<ChatGptTokenRecord, std::string> refresh_chatgpt_tokens(
    const ChatGptTokenRecord& current, const ChatGptOAuthEndpoints& endpoints = {});

// One active loopback authorization attempt. The worker never touches UI or
// Agent state; the owner polls take_result() on its main event loop.
class ChatGptOAuthFlow {
public:
    explicit ChatGptOAuthFlow(ChatGptOAuthEndpoints endpoints = {});
    ~ChatGptOAuthFlow();

    ChatGptOAuthFlow(const ChatGptOAuthFlow&) = delete;
    ChatGptOAuthFlow& operator=(const ChatGptOAuthFlow&) = delete;

    std::expected<std::string, std::string> start(const ChatGptSignInRequest& request);
    void cancel();
    std::expected<void, std::string> submit_callback(std::string callback_url);
    bool active() const { return active_.load(); }
    std::optional<ChatGptOAuthResult> take_result();

private:
    void run(std::stop_token stop_token, ChatGptSignInRequest request,
             std::string state, std::string nonce, std::string verifier,
             std::string redirect_uri);
    void finish(std::optional<ChatGptTokenRecord> tokens, std::string error);
    std::expected<ChatGptTokenRecord, std::string> exchange_code(
        const ChatGptSignInRequest& request, std::string_view code,
        std::string_view issued_client_id, std::string_view nonce,
        std::string_view verifier, std::string_view redirect_uri,
        std::stop_token stop_token);

    ChatGptOAuthEndpoints endpoints_;
    mutable std::mutex mutex_;
    std::optional<ChatGptOAuthResult> result_;
    std::string manual_callback_;
    std::jthread worker_;
    std::atomic<int> listen_fd_{-1};
    std::atomic<bool> active_{false};
};

std::string chatgpt_tokens_to_json(const ChatGptTokenRecord& tokens);
std::expected<ChatGptTokenRecord, std::string> chatgpt_tokens_from_json(std::string_view json);

} // namespace daedalus
