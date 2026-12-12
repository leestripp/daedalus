// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "daedalus/ChatGptOAuth.h"

namespace daedalus {

inline constexpr std::string_view kChatGptOAuthPrefix = "chatgpt-oauth:";

struct ChatGptAccount {
    std::string id;
    std::string reference;
    std::string client_id;
    std::string subject;
    std::string email;
    std::string host_id;
    std::filesystem::path account_path;
    bool connected = false;
};

class ChatGptCredentials {
public:
    static std::expected<std::string, std::string> ensure_host_id(
        const std::filesystem::path& settings_root);
    static std::expected<ChatGptAccount, std::string> create_account(
        const std::filesystem::path& settings_root, const ChatGptTokenRecord& tokens,
        std::string_view host_id);
    static std::expected<ChatGptAccount, std::string> load_account(
        std::string_view reference);
    static std::vector<ChatGptAccount> list_accounts(
        const std::filesystem::path& settings_root);
    static std::expected<void, std::string> save_tokens(
        std::string_view reference, const ChatGptTokenRecord& tokens);
    static std::expected<ChatGptTokenRecord, std::string> load_tokens(
        std::string_view reference);
    static std::expected<std::string, std::string> access_token(
        std::string_view reference, bool force_refresh = false,
        std::string_view rejected_access_token = {},
        const ChatGptOAuthEndpoints& endpoints = {});
    // Always clears local tokens. A non-empty result warning means remote
    // revocation was not confirmed; the account/client mapping is retained.
    static std::expected<std::string, std::string> sign_out(
        std::string_view reference, const ChatGptOAuthEndpoints& endpoints = {});
};

} // namespace daedalus
