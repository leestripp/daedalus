// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <expected>
#include <string>
#include <vector>

#include "daedalus/ChatGptCredentials.h"
#include "daedalus/settings.h"

namespace daedalus {

struct ChatGptModelSyncResult {
    bool success = false;
    std::vector<std::string> model_names;
    std::string error;
};

std::expected<ProviderConfig, std::string> upsert_chatgpt_provider(
    SettingsStore& store, const ChatGptAccount& account);

// Network discovery runs outside the settings transaction. Existing model
// knobs survive a refresh; stale models for this account alone are removed.
ChatGptModelSyncResult sync_chatgpt_models(
    SettingsStore& store, const ChatGptAccount& account);

} // namespace daedalus
