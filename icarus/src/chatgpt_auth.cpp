// SPDX-License-Identifier: BSL-1.0
#include "chatgpt_auth.h"

#include <daedalus/ChatGptCredentials.h>
#include <daedalus/ChatGptOAuth.h>
#include <daedalus/ChatGptProvisioning.h>
#include <daedalus/settings.h>

#include <algorithm>
#include <chrono>
#include <optional>
#include <iostream>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <poll.h>
#include <unistd.h>
#endif

namespace icarus {
namespace {

std::optional<daedalus::ChatGptAccount> find_account(
    const std::filesystem::path& home, const std::string& id, std::ostream& out) {
    const auto accounts = daedalus::ChatGptCredentials::list_accounts(home);
    if (id.empty()) return std::nullopt;
    if (const auto it = std::find_if(accounts.begin(), accounts.end(),
            [&id](const auto& account) { return account.id == id; }); it != accounts.end()) {
        return *it;
    }
    out << "No saved ChatGPT account has ID '" << id << "'.\n";
    return std::nullopt;
}

void print_account(const daedalus::ChatGptAccount& account, std::ostream& out) {
    out << "  " << account.id << "  "
        << (account.email.empty() ? "(email unavailable)" : account.email)
        << (account.connected ? "  [connected]" : "  [signed out]") << '\n';
}

} // namespace

void list_chatgpt_accounts(const std::filesystem::path& home, std::ostream& out) {
    const auto accounts = daedalus::ChatGptCredentials::list_accounts(home);
    if (accounts.empty()) {
        out << "No ChatGPT accounts registered. Use /chatgpt-login or --chatgpt-login.\n";
        return;
    }
    out << "ChatGPT accounts:\n";
    for (const auto& account : accounts) print_account(account, out);
}

// std::getline requires a mutable stream; cppcheck's const suggestion is invalid.
// cppcheck-suppress constParameterReference
int chatgpt_sign_in(const std::filesystem::path& home, const std::string& account_id,
                    std::istream& input, std::ostream& out) {
    daedalus::ChatGptSignInRequest request;
    request.agent_name = "Icarus";
    if (account_id.empty()) {
        auto host = daedalus::ChatGptCredentials::ensure_host_id(home);
        if (!host) { out << "ChatGPT sign-in failed: " << host.error() << '\n'; return 1; }
        request.host_id = *host;
    } else {
        auto account = find_account(home, account_id, out);
        if (!account) return 1;
        request.client_id = account->client_id;
        request.host_id = account->host_id;
        request.expected_subject = account->subject;
        request.login_hint = account->email;
        // No id_token_hint in the printed URL: retained ID tokens stay private.
    }
    daedalus::ChatGptOAuthFlow flow;
    auto url = flow.start(request);
    if (!url) { out << "ChatGPT sign-in failed: " << url.error() << '\n'; return 1; }
    out << "Open this URL in your normal system browser:\n\n" << *url
        << "\n\nComplete the OpenAI sign-in. The loopback listener is ready. "
           "If the redirect is not detected, paste the final full 127.0.0.1 callback URL here.\n"
           "Waiting for authorization (Ctrl+C cancels)...\n" << std::flush;

    std::optional<daedalus::ChatGptOAuthResult> result;
    while (!result) {
        if (auto completed = flow.take_result()) {
            result = std::move(completed);
            break;
        }
#ifndef _WIN32
        pollfd descriptor{};
        descriptor.fd = STDIN_FILENO;
        descriptor.events = POLLIN;
        const int ready = ::poll(&descriptor, 1, 50);
        if (input.good() && ready > 0 && (descriptor.revents & (POLLIN | POLLHUP))) {
            std::string line;
            if (std::getline(input, line)) {
                if (!line.empty()) {
                    auto submitted = flow.submit_callback(line);
                    if (!submitted) out << submitted.error() << '\n';
                    else out << "Completing the pasted callback...\n" << std::flush;
                }
            }
        }
#else
        (void)input;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
#endif
    }
    if (!result->tokens) {
        out << "ChatGPT sign-in failed: " << result->error << '\n';
        return 1;
    }

    auto account = [&]() -> std::expected<daedalus::ChatGptAccount, std::string> {
        if (account_id.empty()) {
            auto host = daedalus::ChatGptCredentials::ensure_host_id(home);
            if (!host) return std::unexpected(host.error());
            return daedalus::ChatGptCredentials::create_account(home, *result->tokens, *host);
        }
        auto existing = find_account(home, account_id, out);
        if (!existing) return std::unexpected("The saved ChatGPT account disappeared");
        auto saved = daedalus::ChatGptCredentials::save_tokens(existing->reference, *result->tokens);
        if (!saved) return std::unexpected(saved.error());
        return *existing;
    }();
    if (!account) { out << "Could not save ChatGPT credentials: " << account.error() << '\n'; return 1; }
    auto store = daedalus::SettingsStore::for_home(home);
    auto provider = daedalus::upsert_chatgpt_provider(store, *account);
    if (!provider) { out << provider.error() << '\n'; return 1; }
    out << "Verified ChatGPT account: "
        << (account->email.empty() ? account->subject : account->email)
        << "\nDiscovering account models...\n" << std::flush;
    auto models = daedalus::sync_chatgpt_models(store, *account);
    if (!models.success) {
        out << "Signed in, but model discovery failed: " << models.error << '\n';
        return 1;
    }
    out << "Synchronized " << models.model_names.size() << " model(s):\n";
    for (const auto& name : models.model_names) {
        const auto model = store.get_model(name);
        out << "  " << name;
        if (model) out << "  -> " << model->model_id;
        out << '\n';
    }
    out << "Use /model to select a model, or restart with --model NAME.\n";
    return 0;
}

int chatgpt_sign_out(const std::filesystem::path& home, const std::string& account_id,
                     std::ostream& out) {
    auto account = find_account(home, account_id, out);
    if (!account) return 1;
    auto result = daedalus::ChatGptCredentials::sign_out(account->reference);
    if (!result) { out << "ChatGPT sign-out failed: " << result.error() << '\n'; return 1; }
    if (!result->empty()) out << *result << '\n';
    else out << "Signed out. The account/client mapping is retained for /chatgpt-login " << account_id << ".\n";
    return 0;
}

} // namespace icarus
