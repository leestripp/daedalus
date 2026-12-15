#pragma once
#include <curl/curl.h>
#include <memory>
#include <nlohmann/json.hpp>
#include <workbench/vault.h>

namespace monkeybyte {
class VaultBroker {
    using Json = nlohmann::json;

  public:
    static Json definition() {
        Json schema = {{"type", "object"},
                       {"required", Json::array({"action"})},
                       {"additionalProperties", false},
                       {"properties",
                        {{"action", {{"type", "string"}, {"enum", Json::array({"list", "check"})}}},
                         {"name", {{"type", "string"}}}}}};
        return {{"type", "function"},
                {"function",
                 {{"name", "vault"},
                  {"description",
                   "Ask the user to list vault entry names and kinds, or check a named API key "
                   "using HTTPS HEAD at its stored URL. No secret fields or response body are returned."},
                  {"parameters", schema}}}};
    }

    static Json run(const Json &args, const std::function<bool(const std::string &)> &approve) {
        const Json denied = {{"error", "Vault operation unavailable or denied"}};
        try {
            const auto action = args.value("action", "");
            if (action == "list" && args.size() == 1) {
                if (!approve("Vault request • share entry names and kinds with this CLI?"))
                    return denied;
                Json rows = Json::array();
                for (auto &row : workbench::SecretsVault::global().list())
                    rows.push_back({{"name", row.name}, {"kind", row.kind}});
                return {{"entries", rows}};
            }
            if (action != "check" || args.size() != 2 || !args.at("name").is_string())
                return denied;
            auto name = args.at("name").get<std::string>();
            if (name.empty() || name.size() > 200 ||
                name.find_first_of("\r\n\0", 0, 3) != std::string::npos)
                return denied;
            auto entry = workbench::SecretsVault::global().get(name);
            if (!entry || entry->kind != "api_key")
                return denied;
            const auto &url = entry->fields.at("url");
            const auto &key = entry->fields.at("key");
            // The model cannot choose a destination, set headers or read the response.
            if (!url.starts_with("https://") || url.size() > 1024 || key.empty() ||
                url.find_first_of("@?#\\ \r\n\t\0", 0, 9) != std::string::npos ||
                key.find_first_of("\r\n\0", 0, 3) != std::string::npos)
                return denied;
            if (!approve("Vault request • send " + name + " as Bearer token via HTTPS HEAD to\n" + url +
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
            return {{"http_status", status}};
        } catch (const std::exception &) {
            return denied;
        }
    }
};
} // namespace monkeybyte
