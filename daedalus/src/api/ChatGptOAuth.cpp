// SPDX-License-Identifier: BSL-1.0
#include "daedalus/ChatGptOAuth.h"

#include <openssl/evp.h>
#include <openssl/core_names.h>
#include <openssl/params.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <unordered_map>
#include <functional>
#include <memory>
#include <sstream>

#include "api/HttpSession.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace daedalus {
namespace {

using json = nlohmann::json;
using ScopedEvpPkey = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using ScopedEvpPkeyCtx = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using ScopedEvpMdCtx = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;

std::int64_t unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string base64url_encode(const unsigned char* data, std::size_t size) {
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((size * 4 + 2) / 3);
    for (std::size_t i = 0; i < size; i += 3) {
        const std::uint32_t value = static_cast<std::uint32_t>(data[i]) << 16U |
            (i + 1 < size ? static_cast<std::uint32_t>(data[i + 1]) << 8U : 0U) |
            (i + 2 < size ? static_cast<std::uint32_t>(data[i + 2]) : 0U);
        out.push_back(alphabet[(value >> 18U) & 63U]);
        out.push_back(alphabet[(value >> 12U) & 63U]);
        if (i + 1 < size) out.push_back(alphabet[(value >> 6U) & 63U]);
        if (i + 2 < size) out.push_back(alphabet[value & 63U]);
    }
    return out;
}

std::optional<std::vector<unsigned char>> base64url_decode(std::string_view input) {
    if (input.empty() || input.size() % 4 == 1) return std::nullopt;
    std::array<int, 256> values{};
    values.fill(-1);
    const std::string alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    for (std::size_t i = 0; i < alphabet.size(); ++i) {
        values[static_cast<unsigned char>(alphabet[i])] = static_cast<int>(i);
    }
    std::vector<unsigned char> out;
    out.reserve(input.size() * 3 / 4);
    std::uint32_t value = 0;
    int bits = 0;
    for (const unsigned char c : input) {
        if (values[c] < 0) return std::nullopt;
        value = (value << 6U) | static_cast<std::uint32_t>(values[c]);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<unsigned char>((value >> bits) & 0xffU));
        }
    }
    // Unused trailing bits must be zero; this rejects non-canonical encodings.
    if (bits > 0 && (value & ((1U << bits) - 1U)) != 0) return std::nullopt;
    return out;
}

std::string url_encode(std::string_view value) {
    std::ostringstream out;
    out << std::uppercase << std::hex;
    for (const unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out << static_cast<char>(c);
        } else {
            out << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
        }
    }
    return out.str();
}

std::optional<std::string> url_decode(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '+') {
            out.push_back(' ');
        } else if (value[i] == '%') {
            if (i + 2 >= value.size()) return std::nullopt;
            const int high = hex(value[i + 1]);
            const int low = hex(value[i + 2]);
            if (high < 0 || low < 0) return std::nullopt;
            out.push_back(static_cast<char>((high << 4) | low));
            i += 2;
        } else {
            out.push_back(value[i]);
        }
    }
    return out;
}

std::unordered_map<std::string, std::string> parse_query(std::string_view query) {
    std::unordered_map<std::string, std::string> out;
    while (!query.empty()) {
        const auto end = query.find('&');
        const auto item = query.substr(0, end);
        const auto equals = item.find('=');
        auto key = url_decode(item.substr(0, equals));
        auto value = equals == std::string_view::npos
            ? std::optional<std::string>("")
            : url_decode(item.substr(equals + 1));
        if (key && value) out[*key] = *value;
        if (end == std::string_view::npos) break;
        query.remove_prefix(end + 1);
    }
    return out;
}

std::expected<json, std::string> parse_json(std::string_view body, std::string_view label) {
    try {
        auto value = json::parse(body);
        if (!value.is_object()) return std::unexpected(std::string(label) + " is not an object");
        return value;
    } catch (const std::exception&) {
        return std::unexpected(std::string("Invalid JSON in ") + std::string(label));
    }
}

std::expected<json, std::string> oauth_http_json(
    const net::HttpRequest& request, std::stop_token stop_token, std::string_view label) {
    auto future = net::HttpSession::get_instance().submit_cancellable(request, stop_token);
    auto response = future.get();
    if (!response) return std::unexpected(std::string(label) + ": " + net::to_string(response.error()));
    if (response->body_truncated) return std::unexpected(std::string(label) + ": response too large");
    auto body = parse_json(response->body, label);
    if (!response->ok()) {
        std::string detail;
        if (body) {
            detail = (*body).value("error_description", "");
            if (detail.empty() && (*body)["error"].is_string()) detail = (*body).value("error", "");
            if (detail.empty()) detail = (*body).value("message", "");
        }
        return std::unexpected(std::string(label) + " failed (HTTP " +
            std::to_string(response->status_code) + ")" + (detail.empty() ? "" : ": " + detail));
    }
    return body;
}

std::vector<std::string> split_scopes(std::string_view scopes) {
    std::vector<std::string> out;
    std::istringstream input{std::string(scopes)};
    std::string scope;
    while (input >> scope) out.push_back(scope);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool has_scope(const std::vector<std::string>& scopes, std::string_view wanted) {
    return std::find(scopes.begin(), scopes.end(), wanted) != scopes.end();
}

std::expected<ChatGptTokenRecord, std::string> tokens_from_response(
    const json& body, const ChatGptTokenRecord* previous, std::string_view client_id) {
  try {
    ChatGptTokenRecord out = previous ? *previous : ChatGptTokenRecord{};
    out.client_id = std::string(client_id);
    out.issuer = previous ? previous->issuer : "https://auth.openai.com";
    out.access_token = body.value("access_token", "");
    out.token_type = body.value("token_type", "Bearer");
    if (body.contains("refresh_token")) out.refresh_token = body.value("refresh_token", "");
    if (body.contains("id_token")) out.id_token = body.value("id_token", "");
    if (body.contains("scope")) out.scopes = split_scopes(body.value("scope", ""));
    if (out.access_token.empty() || out.refresh_token.empty() || out.id_token.empty()) {
        return std::unexpected("Token response omitted access, refresh, or ID token");
    }
    const auto expires_in = body.value("expires_in", 0);
    if (expires_in <= 0) return std::unexpected("Token response has an invalid expiry");
    out.expires_at = unix_now() + expires_in;
    out.earliest_refresh_at = body.value("earliest_refresh_at", std::int64_t{0});
    if (!has_scope(out.scopes, "chatgpt.tokens.use.direct")) {
        return std::unexpected("ChatGPT plan use is not enabled for this account (missing chatgpt.tokens.use.direct scope)");
    }
    return out;
  } catch (const json::exception&) {
    return std::unexpected("Token response contains invalid field types");
  }
}

std::string html_page(std::string_view title, std::string_view message) {
    // All dynamic values passed here are fixed application strings, not callback data.
    return "<!doctype html><html><head><meta charset=\"utf-8\"><title>" +
        std::string(title) + "</title></head><body style=\"font-family:sans-serif;margin:3em\">"
        "<h1>" + std::string(title) + "</h1><p>" + std::string(message) +
        "</p></body></html>";
}

#ifndef _WIN32
void send_http(int fd, int status, std::string_view status_text, const std::string& body) {
    std::ostringstream response;
    response << "HTTP/1.1 " << status << ' ' << status_text << "\r\n"
             << "Content-Type: text/html; charset=utf-8\r\n"
             << "Content-Length: " << body.size() << "\r\n"
             << "Cache-Control: no-store\r\nConnection: close\r\n"
             << "X-Content-Type-Options: nosniff\r\n\r\n" << body;
    const auto text = response.str();
    std::size_t sent = 0;
    while (sent < text.size()) {
        const auto count = ::send(fd, text.data() + sent, text.size() - sent, MSG_NOSIGNAL);
        if (count <= 0) break;
        sent += static_cast<std::size_t>(count);
    }
}
#endif

} // namespace

std::string random_urlsafe_token(std::size_t byte_count) {
    std::vector<unsigned char> bytes(byte_count);
    if (byte_count == 0 || RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        throw std::runtime_error("OpenSSL could not generate secure random bytes");
    }
    return base64url_encode(bytes.data(), bytes.size());
}

std::string random_uuid_urn() {
    std::array<unsigned char, 16> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        throw std::runtime_error("OpenSSL could not generate a host identifier");
    }
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0fU) | 0x40U);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3fU) | 0x80U);
    std::ostringstream out;
    out << "urn:uuid:" << std::hex << std::setfill('0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out << '-';
        out << std::setw(2) << static_cast<int>(bytes[i]);
    }
    return out.str();
}

std::string pkce_s256_challenge(std::string_view verifier) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    unsigned int size = 0;
    ScopedEvpMdCtx ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1 ||
        EVP_DigestUpdate(ctx.get(), verifier.data(), verifier.size()) != 1 ||
        EVP_DigestFinal_ex(ctx.get(), digest.data(), &size) != 1) {
        throw std::runtime_error("Could not create PKCE challenge");
    }
    return base64url_encode(digest.data(), size);
}

std::string oauth_form_encode(const std::vector<std::pair<std::string, std::string>>& fields) {
    std::string out;
    for (const auto& [key, value] : fields) {
        if (!out.empty()) out.push_back('&');
        out += url_encode(key);
        out.push_back('=');
        out += url_encode(value);
    }
    return out;
}

std::expected<nlohmann::json, std::string> validate_chatgpt_id_token(
    std::string_view id_token, std::string_view expected_client_id,
    std::string_view expected_nonce, std::string_view jwks_json,
    std::string_view expected_issuer, std::int64_t now_unix) {
  try {
    const auto first = id_token.find('.');
    const auto second = first == std::string_view::npos ? std::string_view::npos : id_token.find('.', first + 1);
    if (first == std::string_view::npos || second == std::string_view::npos ||
        id_token.find('.', second + 1) != std::string_view::npos) {
        return std::unexpected("ID token is not a three-part JWT");
    }
    const auto header_bytes = base64url_decode(id_token.substr(0, first));
    const auto payload_bytes = base64url_decode(id_token.substr(first + 1, second - first - 1));
    const auto signature = base64url_decode(id_token.substr(second + 1));
    if (!header_bytes || !payload_bytes || !signature) return std::unexpected("ID token has invalid base64url encoding");
    const std::string header_text(header_bytes->begin(), header_bytes->end());
    const std::string payload_text(payload_bytes->begin(), payload_bytes->end());
    auto header = parse_json(header_text, "ID token header");
    auto payload = parse_json(payload_text, "ID token payload");
    auto jwks = parse_json(jwks_json, "OpenAI JWKS");
    if (!header || !payload || !jwks) return std::unexpected("Could not parse ID token validation data");
    if (header->value("alg", "") != "RS256") return std::unexpected("ID token is not signed with RS256");
    const std::string kid = header->value("kid", "");
    if (kid.empty()) return std::unexpected("ID token has no key ID");
    if (payload->value("iss", "") != expected_issuer) return std::unexpected("ID token issuer does not match OpenAI");
    const auto& aud = (*payload)["aud"];
    const bool audience_matches = aud.is_string() ? aud.get<std::string>() == expected_client_id :
        aud.is_array() && std::find(aud.begin(), aud.end(), expected_client_id) != aud.end();
    if (!audience_matches) return std::unexpected("ID token audience does not match the issued client");
    if (payload->value("nonce", "") != expected_nonce) return std::unexpected("ID token nonce does not match this sign-in attempt");
    if (!payload->contains("exp") || !(*payload)["exp"].is_number_integer() ||
        payload->value("exp", std::int64_t{0}) <= (now_unix > 0 ? now_unix : unix_now())) {
        return std::unexpected("ID token is expired or has no valid expiry");
    }
    if (payload->contains("nbf") && (!(*payload)["nbf"].is_number_integer() ||
        payload->value("nbf", std::int64_t{0}) > (now_unix > 0 ? now_unix : unix_now()) + 60)) {
        return std::unexpected("ID token is not valid yet");
    }
    if (payload->value("sub", "").empty()) return std::unexpected("ID token has no account subject");

    const auto keys = jwks->find("keys");
    if (keys == jwks->end() || !keys->is_array()) return std::unexpected("OpenAI JWKS has no keys");
    const json* selected = nullptr;
    for (const auto& key : *keys) {
        if (key.value("kid", "") == kid) { selected = &key; break; }
    }
    if (!selected) return std::unexpected("No OpenAI JWKS key matches the ID token");
    if (selected->value("kty", "") != "RSA") return std::unexpected("OpenAI ID token key is not RSA");
    const auto n = base64url_decode(selected->value("n", ""));
    const auto e = base64url_decode(selected->value("e", ""));
    if (!n || !e || n->empty() || e->empty()) return std::unexpected("OpenAI JWKS RSA parameters are invalid");

    EVP_PKEY* raw_key = nullptr;
    ScopedEvpPkeyCtx key_context(EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr), EVP_PKEY_CTX_free);
    // JWK integers are unsigned big-endian. OSSL_PARAM_BN consumes the
    // platform-native little-endian byte representation on this OpenSSL API.
    auto n_data = *n;
    auto e_data = *e;
    std::reverse(n_data.begin(), n_data.end());
    std::reverse(e_data.begin(), e_data.end());
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_BN(OSSL_PKEY_PARAM_RSA_N, n_data.data(), n_data.size()),
        OSSL_PARAM_construct_BN(OSSL_PKEY_PARAM_RSA_E, e_data.data(), e_data.size()),
        OSSL_PARAM_construct_end()
    };
    if (!key_context || EVP_PKEY_fromdata_init(key_context.get()) <= 0 ||
        EVP_PKEY_fromdata(key_context.get(), &raw_key, EVP_PKEY_PUBLIC_KEY, parameters) <= 0) {
        return std::unexpected("Could not construct the OpenAI public key");
    }
    ScopedEvpPkey key(raw_key, EVP_PKEY_free);
    ScopedEvpMdCtx verify(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    const auto signing_input = id_token.substr(0, second);
    if (!verify || EVP_DigestVerifyInit(verify.get(), nullptr, EVP_sha256(), nullptr, key.get()) != 1) {
        return std::unexpected("Could not initialize ID token signature validation");
    }
    if (EVP_DigestVerifyUpdate(verify.get(), signing_input.data(), signing_input.size()) != 1 ||
        EVP_DigestVerifyFinal(verify.get(), signature->data(), signature->size()) != 1) {
        return std::unexpected("ID token signature validation failed");
    }
    return *payload;
  } catch (const json::exception&) {
    return std::unexpected("ID token or OpenAI JWKS contains invalid field types");
  }
}

std::expected<ChatGptTokenRecord, std::string> refresh_chatgpt_tokens(
    const ChatGptTokenRecord& current, const ChatGptOAuthEndpoints& endpoints) {
    if (current.client_id.empty() || current.refresh_token.empty()) {
        return std::unexpected("No ChatGPT client registration or refresh token is saved");
    }
    net::HttpRequest request;
    request.url = endpoints.token;
    request.method = "POST";
    request.timeout_seconds = 30;
    request.max_response_bytes = 1024 * 1024;
    request.user_agent = "MonkeyByte/1.0";
    request.headers = {"Content-Type: application/x-www-form-urlencoded", "Accept: application/json"};
    request.body = oauth_form_encode({
        {"grant_type", "refresh_token"}, {"client_id", current.client_id},
        {"refresh_token", current.refresh_token}, {"resource", std::string(kChatGptResource)}
    });
    auto body = oauth_http_json(request, {}, "ChatGPT token refresh");
    if (!body) return std::unexpected(body.error());
    auto tokens = tokens_from_response(*body, &current, current.client_id);
    if (!tokens) return tokens;
    // The original validated ID token remains the reauthorization hint. An
    // access-token refresh must not silently switch the selected identity.
    tokens->id_token = current.id_token;
    tokens->subject = current.subject;
    tokens->email = current.email;
    tokens->issuer = current.issuer;
    return tokens;
}

ChatGptOAuthFlow::ChatGptOAuthFlow(ChatGptOAuthEndpoints endpoints)
    : endpoints_(std::move(endpoints)) {}

ChatGptOAuthFlow::~ChatGptOAuthFlow() { cancel(); }

std::expected<std::string, std::string> ChatGptOAuthFlow::start(
    const ChatGptSignInRequest& request) {
#ifdef _WIN32
    (void)request;
    return std::unexpected("ChatGPT loopback sign-in is not implemented on Windows yet");
#else
    if (active()) return std::unexpected("A ChatGPT sign-in attempt is already active");
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
    }
    {
        std::lock_guard lock(mutex_);
        result_.reset();
    }
    if (request.host_id.empty()) return std::unexpected("ChatGPT sign-in needs a persistent host identifier");

    std::string state;
    std::string nonce;
    std::string verifier;
    try {
        state = random_urlsafe_token();
        nonce = random_urlsafe_token();
        verifier = random_urlsafe_token(64);
    } catch (const std::exception& e) {
        return std::unexpected(e.what());
    }

    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return std::unexpected("Could not create the ChatGPT callback listener");
    std::unique_ptr<void, std::function<void(void*)>> close_guard(
        reinterpret_cast<void*>(static_cast<intptr_t>(fd)), [](void* raw) {
            ::close(static_cast<int>(reinterpret_cast<intptr_t>(raw)));
        });
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    socklen_t address_size = static_cast<socklen_t>(sizeof(address));
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(fd, 4) != 0 || ::getsockname(fd, reinterpret_cast<sockaddr*>(&address),
            &address_size) != 0) {
        return std::unexpected("Could not bind the ChatGPT callback to 127.0.0.1");
    }
    const auto port = ntohs(address.sin_port);
    const std::string redirect_uri = "http://127.0.0.1:" + std::to_string(port) + "/auth/callback";
    const bool registration = request.client_id.empty();
    std::vector<std::pair<std::string, std::string>> parameters = {
        {"client_id", registration ? "dynamic_agent_client" : request.client_id},
        {"ext_agent_host_id", request.host_id},
        {"response_type", "code"}, {"redirect_uri", redirect_uri},
        {"scope", "openid profile email offline_access resource.invoke chatgpt.tokens.use.direct"},
        {"resource", std::string(kChatGptResource)}, {"state", state}, {"nonce", nonce},
        {"code_challenge_method", "S256"}, {"code_challenge", pkce_s256_challenge(verifier)}
    };
    if (registration) parameters.emplace_back("agent_name_hint", request.agent_name);
    if (!registration && !request.id_token_hint.empty()) parameters.emplace_back("id_token_hint", request.id_token_hint);
    if (!registration && !request.login_hint.empty()) parameters.emplace_back("login_hint", request.login_hint);
    const std::string url = endpoints_.authorization + "?" + oauth_form_encode(parameters);

    listen_fd_.store(fd);
    active_.store(true);
    close_guard.release();
    worker_ = std::jthread([this, request, state, nonce, verifier, redirect_uri](std::stop_token stop) mutable {
        run(stop, std::move(request), std::move(state), std::move(nonce),
            std::move(verifier), std::move(redirect_uri));
    });
    return url;
#endif
}

void ChatGptOAuthFlow::cancel() {
    worker_.request_stop();
#ifndef _WIN32
    const int fd = listen_fd_.exchange(-1);
    if (fd >= 0) {
        ::shutdown(fd, SHUT_RDWR);
        ::close(fd);
    }
#endif
    if (worker_.joinable()) worker_.join();
    active_.store(false);
}

std::expected<void, std::string> ChatGptOAuthFlow::submit_callback(std::string callback_url) {
    if (!active()) return std::unexpected("No ChatGPT sign-in attempt is active");
    if (!callback_url.starts_with("http://127.0.0.1:") ||
        callback_url.find("/auth/callback?") == std::string::npos) {
        return std::unexpected("Paste the complete http://127.0.0.1 callback URL containing /auth/callback");
    }
    {
        std::lock_guard lock(mutex_);
        if (!manual_callback_.empty()) return std::unexpected("A pasted callback is already being processed");
        manual_callback_ = std::move(callback_url);
    }
    return {};
}

std::optional<ChatGptOAuthResult> ChatGptOAuthFlow::take_result() {
    std::lock_guard lock(mutex_);
    auto result = std::move(result_);
    result_.reset();
    return result;
}

void ChatGptOAuthFlow::finish(std::optional<ChatGptTokenRecord> tokens, std::string error) {
    {
        std::lock_guard lock(mutex_);
        result_ = ChatGptOAuthResult{std::move(tokens), std::move(error)};
    }
    active_.store(false);
#ifndef _WIN32
    const int fd = listen_fd_.exchange(-1);
    if (fd >= 0) {
        ::shutdown(fd, SHUT_RDWR);
        ::close(fd);
    }
#endif
}

std::expected<ChatGptTokenRecord, std::string> ChatGptOAuthFlow::exchange_code(
    const ChatGptSignInRequest& request, std::string_view code,
    std::string_view issued_client_id, std::string_view nonce,
    std::string_view verifier, std::string_view redirect_uri,
    std::stop_token stop_token) {
    net::HttpRequest token_request;
    token_request.url = endpoints_.token;
    token_request.method = "POST";
    token_request.timeout_seconds = 30;
    token_request.max_response_bytes = 1024 * 1024;
    token_request.user_agent = "MonkeyByte/1.0";
    token_request.headers = {"Content-Type: application/x-www-form-urlencoded", "Accept: application/json"};
    token_request.body = oauth_form_encode({
        {"grant_type", "authorization_code"}, {"client_id", std::string(issued_client_id)},
        {"code", std::string(code)}, {"code_verifier", std::string(verifier)},
        {"redirect_uri", std::string(redirect_uri)}, {"resource", std::string(kChatGptResource)}
    });
    auto token_body = oauth_http_json(token_request, stop_token, "ChatGPT code exchange");
    if (!token_body) return std::unexpected(token_body.error());
    auto tokens = tokens_from_response(*token_body, nullptr, issued_client_id);
    if (!tokens) return tokens;

    net::HttpRequest jwks_request;
    jwks_request.url = endpoints_.jwks;
    jwks_request.timeout_seconds = 30;
    jwks_request.max_response_bytes = 1024 * 1024;
    jwks_request.user_agent = "MonkeyByte/1.0";
    jwks_request.headers = {"Accept: application/json"};
    auto jwks = oauth_http_json(jwks_request, stop_token, "OpenAI public keys");
    if (!jwks) return std::unexpected(jwks.error());
    auto claims = validate_chatgpt_id_token(tokens->id_token, issued_client_id,
        nonce, jwks->dump(), endpoints_.issuer);
    if (!claims) return std::unexpected(claims.error());
    if (!request.expected_subject.empty() && claims->value("sub", "") != request.expected_subject) {
        return std::unexpected("The signed-in ChatGPT account does not match the selected saved account");
    }
    tokens->subject = claims->value("sub", "");
    tokens->email = claims->value("email", "");
    tokens->issuer = endpoints_.issuer;
    return tokens;
}

void ChatGptOAuthFlow::run(std::stop_token stop_token, ChatGptSignInRequest request,
                           std::string state, std::string nonce, std::string verifier,
                           std::string redirect_uri) {
#ifndef _WIN32
    const int listener = listen_fd_.load();
    auto process_target = [this, &request, &state, &nonce, &verifier, &redirect_uri,
                           stop_token](std::string_view target, int client) -> bool {
        const auto query_start = target.find('?');
        if (target.substr(0, query_start) != "/auth/callback") {
            if (client >= 0) send_http(client, 404, "Not Found", html_page("Not found", "This is not the ChatGPT callback path."));
            return false;
        }
        const auto query = parse_query(query_start == std::string_view::npos ? "" : target.substr(query_start + 1));
        const auto get = [&query](std::string_view key) -> std::string {
            const auto it = query.find(std::string(key));
            return it == query.end() ? "" : it->second;
        };
        if (get("state") != state) {
            if (client >= 0) send_http(client, 400, "Bad Request", html_page("Sign-in rejected", "The sign-in state did not match. Return to MonkeyByte and try again."));
            finish(std::nullopt, "ChatGPT callback state did not match this sign-in attempt");
            return true;
        }
        if (!get("error").empty()) {
            const std::string message = get("error") == "access_denied"
                ? "ChatGPT sign-in was cancelled or plan use was not authorized"
                : "ChatGPT authorization failed: " + get("error");
            if (client >= 0) send_http(client, 400, "Bad Request", html_page("Sign-in not completed", "Return to MonkeyByte for the sign-in result."));
            finish(std::nullopt, message);
            return true;
        }
        const std::string issued_client_id = request.client_id.empty() ? get("client_id") : request.client_id;
        if (issued_client_id.empty() || (!request.client_id.empty() &&
            !get("client_id").empty() && get("client_id") != request.client_id)) {
            if (client >= 0) send_http(client, 400, "Bad Request", html_page("Sign-in rejected", "The client registration did not match. Return to MonkeyByte and try again."));
            finish(std::nullopt, "ChatGPT callback returned a missing or mismatched issued client ID");
            return true;
        }
        if (get("code").empty()) {
            if (client >= 0) send_http(client, 400, "Bad Request", html_page("Sign-in rejected", "No authorization code was returned."));
            finish(std::nullopt, "ChatGPT callback omitted the authorization code");
            return true;
        }
        if (client >= 0) send_http(client, 200, "OK", html_page("ChatGPT connected", "You can close this window and return to MonkeyByte."));
        auto tokens = exchange_code(request, get("code"), issued_client_id, nonce,
                                    verifier, redirect_uri, stop_token);
        if (tokens) finish(std::move(*tokens), "");
        else finish(std::nullopt, tokens.error());
        return true;
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);
    while (!stop_token.stop_requested() && std::chrono::steady_clock::now() < deadline) {
        std::string manual;
        {
            std::lock_guard lock(mutex_);
            manual = std::move(manual_callback_);
            manual_callback_.clear();
        }
        if (!manual.empty()) {
            const auto scheme_end = manual.find("://");
            const auto target_start = manual.find('/', scheme_end == std::string::npos ? 0 : scheme_end + 3);
            if (target_start == std::string::npos) {
                finish(std::nullopt, "The pasted ChatGPT callback URL has no callback path");
                return;
            }
            process_target(manual.substr(target_start), -1);
            return;
        }
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(listener, &read_set);
        timeval timeout{0, 200000};
        const int selected = ::select(listener + 1, &read_set, nullptr, nullptr, &timeout);
        if (selected < 0) {
            if (errno == EINTR) continue;
            finish(std::nullopt, "ChatGPT callback listener failed");
            return;
        }
        if (selected == 0) continue;
        const int client = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            if (stop_token.stop_requested()) break;
            finish(std::nullopt, "Could not accept the ChatGPT browser callback");
            return;
        }
        std::unique_ptr<void, std::function<void(void*)>> close_client(
            reinterpret_cast<void*>(static_cast<intptr_t>(client)), [](void* raw) {
                ::close(static_cast<int>(reinterpret_cast<intptr_t>(raw)));
            });
        timeval receive_timeout{5, 0};
        ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &receive_timeout, sizeof(receive_timeout));
        std::string input;
        std::array<char, 4096> buffer{};
        while (input.find("\r\n\r\n") == std::string::npos && input.size() < 16384) {
            const auto count = ::recv(client, buffer.data(), buffer.size(), 0);
            if (count <= 0) break;
            input.append(buffer.data(), static_cast<std::size_t>(count));
        }
        const auto line_end = input.find("\r\n");
        const std::string line = input.substr(0, line_end);
        if (!line.starts_with("GET ") || line.size() < 5) {
            send_http(client, 405, "Method Not Allowed", html_page("Invalid callback", "Use the ChatGPT sign-in browser window."));
            continue;
        }
        const auto target_end = line.find(' ', 4);
        const std::string target = line.substr(4, target_end - 4);
        if (process_target(target, client)) return;
        continue;
    }
    if (!stop_token.stop_requested()) finish(std::nullopt, "ChatGPT sign-in timed out waiting for the browser callback");
#else
    (void)stop_token; (void)request; (void)state; (void)nonce; (void)verifier; (void)redirect_uri;
#endif
}

std::string chatgpt_tokens_to_json(const ChatGptTokenRecord& tokens) {
    return json{
        {"client_id", tokens.client_id}, {"subject", tokens.subject},
        {"email", tokens.email}, {"issuer", tokens.issuer},
        {"id_token", tokens.id_token}, {"access_token", tokens.access_token},
        {"refresh_token", tokens.refresh_token}, {"token_type", tokens.token_type},
        {"scopes", tokens.scopes}, {"expires_at", tokens.expires_at},
        {"earliest_refresh_at", tokens.earliest_refresh_at}
    }.dump();
}

std::expected<ChatGptTokenRecord, std::string> chatgpt_tokens_from_json(std::string_view text) {
    try {
        const auto body = json::parse(text);
        ChatGptTokenRecord out;
        out.client_id = body.at("client_id").get<std::string>();
        out.subject = body.at("subject").get<std::string>();
        out.email = body.value("email", "");
        out.issuer = body.at("issuer").get<std::string>();
        out.id_token = body.at("id_token").get<std::string>();
        out.access_token = body.at("access_token").get<std::string>();
        out.refresh_token = body.at("refresh_token").get<std::string>();
        out.token_type = body.value("token_type", "Bearer");
        out.scopes = body.at("scopes").get<std::vector<std::string>>();
        out.expires_at = body.at("expires_at").get<std::int64_t>();
        out.earliest_refresh_at = body.value("earliest_refresh_at", std::int64_t{0});
        if (out.client_id.empty() || out.subject.empty() || out.id_token.empty() ||
            out.access_token.empty() || out.refresh_token.empty() || out.expires_at <= 0) {
            return std::unexpected("ChatGPT credential record is incomplete");
        }
        return out;
    } catch (const std::exception&) {
        return std::unexpected("ChatGPT credential record is invalid");
    }
}

} // namespace daedalus
