// SPDX-License-Identifier: BSL-1.0
#include "daedalus/ChatGptProvisioning.h"

#include <unordered_set>

#include "daedalus/model_discovery.h"

namespace daedalus {

std::expected<ProviderConfig, std::string> upsert_chatgpt_provider(
    SettingsStore& store, const ChatGptAccount& account) {
    if (account.id.empty() || account.reference.empty()) {
        return std::unexpected("ChatGPT account has no stable ID or credential reference");
    }
    ProviderConfig provider;
    if (const auto existing = store.get_provider("chatgpt-" + account.id)) provider = *existing;
    provider.name = "chatgpt-" + account.id;
    provider.host = "https://api.openai.com";
    provider.api_key = account.reference;
    provider.chat_endpoint = "/v1/responses";
    provider.discovery_endpoint = "/v1/models";
    provider.plugin = "openai-chatgpt";
    try {
        store.upsert_provider(provider);
    } catch (const std::exception& e) {
        return std::unexpected(std::string("Could not save the ChatGPT provider: ") + e.what());
    }
    return provider;
}

ChatGptModelSyncResult sync_chatgpt_models(
    SettingsStore& store, const ChatGptAccount& account) {
    auto provider = upsert_chatgpt_provider(store, account);
    if (!provider) { ChatGptModelSyncResult out; out.error = provider.error(); return out; }
    ResolvedModelConfig endpoint;
    endpoint.provider = provider->name;
    endpoint.host = provider->host;
    endpoint.api_key = provider->api_key;
    endpoint.chat_endpoint = provider->chat_endpoint;
    endpoint.discovery_endpoint = provider->discovery_endpoint;
    endpoint.plugin = provider->plugin;
    auto discovered = discover_models(endpoint);
    if (!discovered.success) { ChatGptModelSyncResult out; out.error = discovered.error_message; return out; }

    ChatGptModelSyncResult result;
    result.success = true;
    std::unordered_set<std::string> current;
    try {
        store.transaction([&](SettingsStore& transaction) {
            for (const auto& item : discovered.models) {
                const std::string label = item.display_name.empty() ? item.id : item.display_name;
                std::string name = provider->name + "/" + label;
                if (const auto collision = transaction.get_model(name);
                    collision && collision->model_id != item.id) {
                    name += " [" + item.id + "]";
                }
                ModelConfig model;
                if (const auto existing = transaction.get_model(name)) model = *existing;
                model.name = name;
                model.provider = provider->name;
                model.model_id = item.id;
                if (item.context_length > 0) model.max_context_size = static_cast<int>(item.context_length);
                transaction.upsert_model(model);
                current.insert(name);
                result.model_names.push_back(name);
            }
            for (const auto& existing : transaction.list_models()) {
                if (existing.provider == provider->name && !current.contains(existing.name)) {
                    transaction.delete_model(existing.name);
                    if (transaction.get_default_model_name() == existing.name) {
                        transaction.set_default_model_name("");
                    }
                }
            }
            if (transaction.get_default_model_name().empty() && !result.model_names.empty()) {
                transaction.set_default_model_name(result.model_names.front());
            }
        });
    } catch (const std::exception& e) {
        ChatGptModelSyncResult out; out.error = std::string("Could not save discovered ChatGPT models: ") + e.what(); return out;
    }
    return result;
}

} // namespace daedalus
