// SPDX-License-Identifier: BSL-1.0
// ChatGPT Providers-panel state must survive panel and process reconstruction.

#include "monkeybyte/backend/ChatGptStatus.h"

#include <daedalus/ChatGptCredentials.h>
#include <daedalus/ChatGptProvisioning.h>
#include <daedalus/settings.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

namespace {

int failures = 0;

void check(bool condition, const std::string& description) {
    if (condition) {
        std::cout << "  ok: " << description << '\n';
    } else {
        std::cerr << "FAIL: " << description << '\n';
        ++failures;
    }
}

struct Scratch {
    Scratch()
        : path(std::filesystem::temp_directory_path() /
              ("monkeybyte_chatgpt_status_" + daedalus::random_urlsafe_token(9))) {
        std::filesystem::create_directories(path);
    }
    ~Scratch() { std::filesystem::remove_all(path); }
    std::filesystem::path path;
};

daedalus::ChatGptTokenRecord sample_tokens() {
    daedalus::ChatGptTokenRecord tokens;
    tokens.client_id = "oaiapp_test";
    tokens.subject = "subject-1";
    tokens.email = "person@example.test";
    tokens.issuer = "https://issuer.test";
    tokens.id_token = "id-token";
    tokens.access_token = "access-token";
    tokens.refresh_token = "refresh-token";
    tokens.scopes = {"openid", "offline_access", "chatgpt.tokens.use.direct"};
    tokens.expires_at = 4'000'000'000;
    return tokens;
}

} // namespace

int main() {
    Scratch scratch;
    auto store = daedalus::SettingsStore::for_home(scratch.path);
    check(monkeybyte::chatgpt::restored_connection_summary(store) == "Not connected.",
          "no saved account is genuinely not connected");

    auto host = daedalus::ChatGptCredentials::ensure_host_id(scratch.path);
    if (!host) {
        std::cerr << "FAIL: create host ID: " << host.error() << '\n';
        return EXIT_FAILURE;
    }
    auto account = daedalus::ChatGptCredentials::create_account(
        scratch.path, sample_tokens(), *host);
    if (!account) {
        std::cerr << "FAIL: create account: " << account.error() << '\n';
        return EXIT_FAILURE;
    }
    auto provider = daedalus::upsert_chatgpt_provider(store, *account);
    if (!provider) {
        std::cerr << "FAIL: save provider: " << provider.error() << '\n';
        return EXIT_FAILURE;
    }
    daedalus::ModelConfig model;
    model.name = "chatgpt-test/model-one";
    model.provider = provider->name;
    model.model_id = "model-one";
    store.upsert_model(model);
    model.name = "chatgpt-test/model-two";
    model.model_id = "model-two";
    store.upsert_model(model);
    daedalus::ProviderConfig unrelated;
    unrelated.name = "unrelated";
    unrelated.host = "https://provider.test";
    store.upsert_provider(unrelated);
    model.name = "unrelated/model";
    model.provider = unrelated.name;
    model.model_id = "model";
    store.upsert_model(model);

    const auto summary = monkeybyte::chatgpt::restored_connection_summary(store);
    check(summary.starts_with("Connected as person@example.test"),
          "saved account replaces the hard-coded Not connected label");
    check(summary.find("2 saved models") != std::string::npos,
          "restored summary includes only this ChatGPT account's models");
    check(summary.find("restored automatically") != std::string::npos,
          "panel explains that no reconnect action is needed");
    check(monkeybyte::chatgpt::saved_model_count(store, provider->name) == 2 &&
              monkeybyte::chatgpt::saved_model_count(store) == 3,
          "provider row model counts have correct scope");

    // Reconstruct the store and re-read the on-disk account, as opening a new
    // MonkeyByte Providers panel does after an application restart.
    auto reopened = daedalus::SettingsStore::for_home(scratch.path);
    const auto reopened_summary =
        monkeybyte::chatgpt::restored_connection_summary(reopened);
    check(reopened_summary == summary,
          "a reconstructed settings store restores identical connected state");
    check(reopened_summary.find("Not connected") == std::string::npos,
          "regression: connected accounts never display Not connected");

    // The library's remote revocation behavior is covered elsewhere. Remove
    // the local token file here to exercise the panel's explicit signed-out
    // state without making any network request.
    auto token_path = account->account_path;
    const auto filename = token_path.filename().string();
    token_path.replace_filename(
        filename.substr(0, filename.size() - std::string(".account.json").size()) +
        ".tokens.json");
    std::filesystem::remove(token_path);
    check(monkeybyte::chatgpt::restored_connection_summary(reopened).find(
              "signed out") != std::string::npos,
          "an explicit local sign-out remains signed out after reopening");

    std::cout << (failures == 0 ? "\nALL TESTS PASSED\n"
                                : "\n" + std::to_string(failures) + " FAILURES\n");
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
