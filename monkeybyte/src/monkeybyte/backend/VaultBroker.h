#pragma once
#include <curl/curl.h>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <workbench/vault.h>
#include <workbench/settings.h>
#include <chrono>
#include <format>

namespace monkeybyte {
class VaultBroker {
    using Json = nlohmann::json;

  public:
    static bool auto_approve(std::string_view engine, const Json &config) {
        if (engine == "icarus") return config.value("autoApprove", false);
        if (engine == "kimi") return config.value("permissionMode", "") == "auto";
        return engine == "codex" && config.value("approvalPolicy", "") == "never";
    }

    static Json definition() {
        Json schema = {
            {"type", "object"},
            {"required", Json::array({"action"})},
            {"additionalProperties", false},
            {"properties",
             {{"action",
               {{"type", "string"}, {"enum", {"list", "check", "metadata", "exists",
                                           "store", "edit", "get", "delete"}}}},
              {"name", {{"type", "string"}}},
              {"kind", {{"type", "string"}, {"enum", {"login", "note", "api_key", "custom"}}}},
              {"description", {{"type", "string"}}},
              {"fields", {{"type", "object"}, {"additionalProperties", {{"type", "string"}}}}}}}};
        return {{"type", "function"},
                {"function",
                 {{"name", "vault"},
                  {"description",
                   "Under the active CLI approval policy, list entries or use name for exists, metadata, get "
                   "(reveals all secrets to the model), delete, or check (HTTPS HEAD using stored "
                   "api_key url and key, status only). Use store to create or fully replace an entry "
                   "and edit to merge changes. Supply fields (string map, e.g. username/password, "
                   "text or key/url), optional kind and plaintext description. Keep secrets in fields. "
                   "Report failed writes. Never fall back to plaintext files. "
                   "Tool inputs and results may appear in chat history."},
                  {"parameters", schema}}}};
    }

    static Json run(const Json &args, const std::function<bool(const std::string &)> &approve) {
        auto vault = workbench::SecretsVault::global();
        return run(args, approve, vault);
    }

    static Json run(const Json &args, const std::function<bool(const std::string &)> &approve,
                    workbench::SecretsVault &vault) {
        const Json denied = {{"error", "Vault operation unavailable or denied"}};
        try {
            const auto action = args.value("action", "");
            if (action == "list" && args.size() == 1) {
                if (!approve("Vault request • share entry names and kinds with this CLI?"))
                    return denied;
                Json rows = Json::array();
                for (auto &row : vault.list())
                    rows.push_back({{"name", row.name}, {"kind", row.kind}});
                return {{"entries", rows}};
            }
            const bool write = action == "store" || action == "edit";
            const bool named = action == "get" || action == "delete" || action == "check" ||
                               action == "metadata" || action == "exists";
            if ((!write && (!named || args.size() != 2)) || !args.contains("name") ||
                !args.at("name").is_string())
                return denied;
            auto name = args.at("name").get<std::string>();
            if (name.empty() || name.size() > 200 ||
                name.find_first_of("\r\n\0", 0, 3) != std::string::npos)
                return denied;
            // §Vault (2026-12-18) Never include field values in approval text or write receipts.
            const auto target = Json(name).dump(-1, ' ', true);
            if (write) {
                for (const auto &[key, value] : args.items())
                    if (key != "action" && key != "name" && key != "fields" &&
                        key != "kind" && key != "description")
                        return denied;
                workbench::VaultEntry item;
                item.name = name;
                item.kind = args.value("kind", action == "store" ? "custom" : "");
                item.description = args.value("description", "");
                if (args.contains("kind") && item.kind != "login" && item.kind != "note" &&
                    item.kind != "api_key" && item.kind != "custom")
                    return denied;
                if (args.contains("fields")) {
                    if (!args["fields"].is_object()) return denied;
                    for (const auto &[key, value] : args["fields"].items()) {
                        if (key.empty() || !value.is_string()) return denied;
                        item.fields.emplace(key, value.get<std::string>());
                    }
                }
                if (item.fields.empty() && (action == "store" ||
                    (item.kind.empty() && item.description.empty())))
                    return {{"error", "Provide fields or an edit to kind or description"}};
                const auto verb = action == "store" ? "create or completely replace " : "merge changes into ";
                if (!approve(std::string("Vault request • ") + verb + target + "?"))
                    return denied;
                if (action == "store")
                    vault.store(item);
                else if (!vault.edit(name, item.fields, item.kind, item.description))
                    return {{"error", "Entry missing. Use store to create it."}};
                return {{"ok", true}};
            }
            if (action == "delete") {
                if (!approve("Vault request • permanently delete " + target + "?"))
                    return denied;
                vault.remove(name);
                return {{"ok", true}};
            }
            if (action == "get") {
                if (!approve("Vault request • reveal ALL decrypted fields of " + target +
                             " to the CLI and model provider? Secrets may persist in chat history."))
                    return denied;
                auto entry = vault.get(name);
                if (!entry) return {{"error", "Entry missing"}};
                return {{"name", name}, {"kind", entry->kind}, {"description", entry->description},
                        {"fields", entry->fields}};
            }
            if (action == "exists") {
                if (!approve("Vault request • disclose whether " + target + " exists?"))
                    return denied;
                return {{"exists", vault.exists(name)}};
            }
            if (action == "metadata" && !approve("Vault request • share description, kind, timestamps, "
                                                 "expiry and last successful HTTP check for " +
                                                 target + "?"))
                return denied;
            auto entry = vault.get(name);
            if (!entry)
                return denied;
            auto validation_key = "vault.last_http_success." + entry->updated_at + "." + name;
            if (action == "metadata") {
                Json result = {
                    {"description", entry->description},
                    {"kind", entry->kind},
                    {"updated", entry->updated_at},
                    {"created", entry->created_at},
                    {"last_http_success", workbench::SettingsStore::instance().get_string(validation_key)}};
                // Only a calendar date may cross the broker from the optional expiry field.
                if (auto it = entry->fields.find("expires_at"); it != entry->fields.end()) {
                    const auto& date = it->second;
                    if (date.size() == 10 && date[4] == '-' && date[7] == '-' &&
                        date.find_first_not_of("0123456789-") == std::string::npos &&
                        std::count(date.begin(), date.end(), '-') == 2)
                        result["expires_at"] = date;
                }
                return result;
            }
            if (entry->kind != "api_key")
                return denied;
            const auto &url = entry->fields.at("url");
            const auto &key = entry->fields.at("key");
            // Check uses the stored destination and never returns a response body.
            if (!url.starts_with("https://") || url.size() > 1024 || key.empty() ||
                url.find_first_of("@?#\\ \r\n\t\0", 0, 9) != std::string::npos ||
                key.find_first_of("\r\n\0", 0, 3) != std::string::npos)
                return denied;
            if (!approve("Vault request • send " + target + " as Bearer token via HTTPS HEAD to\n" + url +
                         "\nReturn HTTP status only?"))
                return denied;
            std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
            std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
                curl_slist_append(nullptr, ("Authorization: Bearer " + key).c_str()), curl_slist_free_all);
            if (!curl || !headers)
                return denied;
            auto h = curl.get();
            curl_easy_setopt(h, CURLOPT_URL, url.c_str());
            curl_easy_setopt(h, CURLOPT_NOBODY, 1L);
            curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
            curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(h, CURLOPT_TIMEOUT, 12L);
            curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers.get());
            if (curl_easy_perform(h) != CURLE_OK)
                return denied;
            long status = 0;
            curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
            if (status >= 200 && status < 300)
                workbench::SettingsStore::instance().set_string(
                    validation_key, std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::seconds>(
                                                                 std::chrono::system_clock::now())));
            return {{"http_status", status}};
        } catch (const std::exception &) {
            return denied;
        }
    }
};
} // namespace monkeybyte
