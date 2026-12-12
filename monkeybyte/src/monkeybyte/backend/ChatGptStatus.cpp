// SPDX-License-Identifier: BSL-1.0
#include "monkeybyte/backend/ChatGptStatus.h"

#include <daedalus/ChatGptCredentials.h>
#include <daedalus/settings.h>

#include <algorithm>

namespace monkeybyte::chatgpt {

std::size_t saved_model_count(const daedalus::SettingsStore& store,
                              std::string_view provider) {
    const auto models = store.list_models();
    return static_cast<std::size_t>(std::count_if(models.begin(), models.end(),
        [provider](const auto& model) {
            return provider.empty() || model.provider == provider;
        }));
}

std::string restored_connection_summary(daedalus::SettingsStore& store) {
    const auto accounts = daedalus::ChatGptCredentials::list_accounts(
        store.db_path().parent_path());
    if (accounts.empty()) return "Not connected.";

    const auto connected = std::find_if(accounts.begin(), accounts.end(),
        [](const auto& account) { return account.connected; });
    if (connected == accounts.end()) {
        return "ChatGPT is signed out. Choose Continue with ChatGPT to reconnect.";
    }

    std::size_t models = 0;
    for (const auto& account : accounts) {
        if (account.connected) {
            models += saved_model_count(store, "chatgpt-" + account.id);
        }
    }

    std::string summary = "Connected";
    if (!connected->email.empty()) summary += " as " + connected->email;
    summary += models == 0 ? " • no saved models"
        : " • " + std::to_string(models) + " saved model" + (models == 1 ? "" : "s");
    summary += ". Your saved session was restored automatically.";
    return summary;
}

} // namespace monkeybyte::chatgpt
