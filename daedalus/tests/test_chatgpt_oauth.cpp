#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <openssl/evp.h>
#include <openssl/core_names.h>
#include <openssl/pem.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "daedalus/ChatGptCredentials.h"
#include "daedalus/ChatGptOAuth.h"
#include "daedalus/ChatGptProvisioning.h"

using json = nlohmann::json;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

std::string b64url(const unsigned char* data, std::size_t size) {
    static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    for (std::size_t i = 0; i < size; i += 3) {
        const unsigned value = static_cast<unsigned>(data[i]) << 16U |
            (i + 1 < size ? static_cast<unsigned>(data[i + 1]) << 8U : 0U) |
            (i + 2 < size ? static_cast<unsigned>(data[i + 2]) : 0U);
        out += alphabet[(value >> 18U) & 63U];
        out += alphabet[(value >> 12U) & 63U];
        if (i + 1 < size) out += alphabet[(value >> 6U) & 63U];
        if (i + 2 < size) out += alphabet[value & 63U];
    }
    return out;
}
std::string b64url(std::string_view text) {
    return b64url(reinterpret_cast<const unsigned char*>(text.data()), text.size());
}

std::string decode(std::string_view text) {
    std::string out;
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '+') out += ' ';
        else if (text[i] == '%' && i + 2 < text.size()) {
            out += static_cast<char>((hex(text[i + 1]) << 4) | hex(text[i + 2]));
            i += 2;
        } else out += text[i];
    }
    return out;
}
std::string query_param(std::string_view url, std::string_view key) {
    const auto start = url.find('?');
    auto query = url.substr(start == std::string_view::npos ? url.size() : start + 1);
    while (!query.empty()) {
        const auto end = query.find('&');
        const auto part = query.substr(0, end);
        const auto equal = part.find('=');
        if (part.substr(0, equal) == key) return decode(part.substr(equal + 1));
        if (end == std::string_view::npos) break;
        query.remove_prefix(end + 1);
    }
    return "";
}

struct RsaFixture {
    EVP_PKEY* key = nullptr;
    json jwks;
    RsaFixture() {
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr);
        REQUIRE(ctx != nullptr);
        REQUIRE(EVP_PKEY_keygen_init(ctx) > 0);
        unsigned bits = 2048;
        OSSL_PARAM params[] = {OSSL_PARAM_construct_uint("bits", &bits), OSSL_PARAM_construct_end()};
        REQUIRE(EVP_PKEY_CTX_set_params(ctx, params) > 0);
        REQUIRE(EVP_PKEY_generate(ctx, &key) > 0);
        EVP_PKEY_CTX_free(ctx);
        for (const auto& [name, field] : {std::pair{OSSL_PKEY_PARAM_RSA_N, "n"}, {OSSL_PKEY_PARAM_RSA_E, "e"}}) {
            BIGNUM* bn = nullptr;
            REQUIRE(EVP_PKEY_get_bn_param(key, name, &bn) == 1);
            const int size = BN_num_bytes(bn);
            std::vector<unsigned char> bytes(static_cast<std::size_t>(size));
            REQUIRE(BN_bn2bin(bn, bytes.data()) == size);
            jwks["keys"][0][field] = b64url(bytes.data(), bytes.size());
            BN_free(bn);
        }
        jwks["keys"][0]["kty"] = "RSA";
        jwks["keys"][0]["kid"] = "test-key";
    }
    ~RsaFixture() { EVP_PKEY_free(key); }
    std::string sign(std::string_view header, std::string_view payload) const {
        const std::string input = b64url(header) + "." + b64url(payload);
        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        REQUIRE(ctx != nullptr);
        REQUIRE(EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1);
        REQUIRE(EVP_DigestSignUpdate(ctx, input.data(), input.size()) == 1);
        std::size_t size = 0;
        REQUIRE(EVP_DigestSignFinal(ctx, nullptr, &size) == 1);
        std::vector<unsigned char> signature(size);
        REQUIRE(EVP_DigestSignFinal(ctx, signature.data(), &size) == 1);
        EVP_MD_CTX_free(ctx);
        EVP_MD_CTX* verify = EVP_MD_CTX_new();
        REQUIRE(EVP_DigestVerifyInit(verify, nullptr, EVP_sha256(), nullptr, key) == 1);
        REQUIRE(EVP_DigestVerifyUpdate(verify, input.data(), input.size()) == 1);
        REQUIRE(EVP_DigestVerifyFinal(verify, signature.data(), size) == 1);
        EVP_MD_CTX_free(verify);
        return input + "." + b64url(signature.data(), size);
    }
};

class Server {
public:
    Server() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        REQUIRE(::listen(listen_fd_, 8) == 0);
        socklen_t size = sizeof(address);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &size) == 0);
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this] { run(); });
    }
    ~Server() {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        if (worker_.joinable()) worker_.join();
    }
    std::string endpoint(std::string_view path) const {
        return "http://127.0.0.1:" + std::to_string(port_) + std::string(path);
    }
    void set(std::string path, json response) {
        std::lock_guard lock(mutex_);
        responses_[std::move(path)] = response.dump();
    }
    std::vector<std::string> requests(std::string_view path) const {
        std::lock_guard lock(mutex_);
        std::vector<std::string> out;
        for (const auto& [request_path, request] : requests_) if (request_path == path) out.push_back(request);
        return out;
    }
private:
    void run() {
        while (true) {
            const int fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) break;
            std::string request;
            std::size_t content_length = 0;
            char buffer[4096];
            while (true) {
                const auto count = ::recv(fd, buffer, sizeof(buffer), 0);
                if (count <= 0) break;
                request.append(buffer, static_cast<std::size_t>(count));
                const auto header_end = request.find("\r\n\r\n");
                if (header_end != std::string::npos) {
                    const auto marker = request.find("Content-Length:");
                    if (marker != std::string::npos && marker < header_end) {
                        content_length = static_cast<std::size_t>(std::stoul(request.substr(marker + 15)));
                    }
                    if (request.size() >= header_end + 4 + content_length) break;
                }
            }
            const auto line_end = request.find("\r\n");
            const auto path_start = request.find(' ') + 1;
            const auto path_end = request.find(' ', path_start);
            const std::string path = request.substr(path_start, path_end - path_start);
            std::string body = "{}";
            int status = 404;
            {
                std::lock_guard lock(mutex_);
                requests_.emplace_back(path, request);
                if (const auto it = responses_.find(path); it != responses_.end()) {
                    body = it->second;
                    status = 200;
                }
            }
            const std::string response = "HTTP/1.1 " + std::to_string(status) + " OK\r\n"
                "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body;
            (void)line_end;
            ::send(fd, response.data(), response.size(), MSG_NOSIGNAL);
            ::close(fd);
        }
    }
    int listen_fd_ = -1;
    int port_ = 0;
    std::thread worker_;
    mutable std::mutex mutex_;
    std::map<std::string, std::string> responses_;
    std::vector<std::pair<std::string, std::string>> requests_;
};

void callback(std::string_view redirect_uri, std::string_view query) {
    const auto prefix = std::string("http://127.0.0.1:");
    REQUIRE(redirect_uri.starts_with(prefix));
    const auto port_end = redirect_uri.find(':', prefix.size());
    const int port = std::stoi(std::string(redirect_uri.substr(prefix.size(), port_end - prefix.size())));
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    const std::string request = "GET /auth/callback?" + std::string(query) + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    REQUIRE(::send(fd, request.data(), request.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(request.size()));
    char buffer[1024];
    while (::recv(fd, buffer, sizeof(buffer), 0) > 0) {}
    ::close(fd);
}

struct Scratch {
    fs::path path = fs::temp_directory_path() / ("chatgpt-oauth-test-" + daedalus::random_urlsafe_token(9));
    Scratch() { fs::create_directories(path); }
    ~Scratch() { std::error_code ec; fs::remove_all(path, ec); }
};

daedalus::ChatGptTokenRecord sample_tokens() {
    daedalus::ChatGptTokenRecord out;
    out.client_id = "oaiapp_test";
    out.subject = "subject-1";
    out.email = "person@example.test";
    out.issuer = "https://auth.openai.com";
    out.id_token = "id-token";
    out.access_token = "access-token";
    out.refresh_token = "refresh-token";
    out.scopes = {"openid", "chatgpt.tokens.use.direct"};
    out.expires_at = std::time(nullptr) + 3600;
    return out;
}

} // namespace

TEST_CASE("PKCE uses RFC 7636 S256 and secure URL-safe state") {
    CHECK(daedalus::pkce_s256_challenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") == "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
    const auto state = daedalus::random_urlsafe_token();
    CHECK(state.size() >= 40);
    CHECK(state.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") == std::string::npos);
    CHECK(daedalus::random_uuid_urn().starts_with("urn:uuid:"));
}

TEST_CASE("Full dynamic registration validates callback, exchange and signed identity") {
    RsaFixture rsa;
    Server server;
    daedalus::ChatGptOAuthEndpoints endpoints;
    endpoints.authorization = "https://authorize.test/authorize";
    endpoints.token = server.endpoint("/token");
    endpoints.jwks = server.endpoint("/jwks");
    endpoints.issuer = "https://issuer.test";
    daedalus::ChatGptOAuthFlow flow(endpoints);
    daedalus::ChatGptSignInRequest request;
    request.host_id = "urn:uuid:host-1";
    request.agent_name = "MonkeyByte";
    auto url = flow.start(request);
    REQUIRE(url);
    CHECK(query_param(*url, "client_id") == "dynamic_agent_client");
    CHECK(query_param(*url, "agent_name_hint") == "MonkeyByte");
    CHECK(query_param(*url, "ext_agent_host_id") == "urn:uuid:host-1");
    CHECK(query_param(*url, "resource") == "https://api.openai.com/v1");
    CHECK(query_param(*url, "code_challenge_method") == "S256");
    const auto redirect = query_param(*url, "redirect_uri");
    CHECK(redirect.starts_with("http://127.0.0.1:"));
    CHECK(redirect.ends_with("/auth/callback"));

    const json claims = {{"iss", endpoints.issuer}, {"aud", "oaiapp_test"},
        {"sub", "subject-1"}, {"email", "person@example.test"},
        {"nonce", query_param(*url, "nonce")}, {"exp", std::time(nullptr) + 300}};
    const auto jwt = rsa.sign(json{{"alg", "RS256"}, {"kid", "test-key"}}.dump(), claims.dump());
    server.set("/jwks", rsa.jwks);
    server.set("/token", {{"access_token", "access-token"}, {"refresh_token", "refresh-token"},
        {"id_token", jwt}, {"token_type", "Bearer"}, {"expires_in", 3600},
        {"scope", "openid profile offline_access resource.invoke chatgpt.tokens.use.direct"}});
    callback(redirect, "code=test-code&state=" + query_param(*url, "state") + "&client_id=oaiapp_test");
    std::optional<daedalus::ChatGptOAuthResult> result;
    for (int i = 0; i < 100 && !result; ++i) {
        result = flow.take_result();
        if (!result) std::this_thread::sleep_for(20ms);
    }
    REQUIRE(result);
    CAPTURE(result->error);
    REQUIRE(result->error.empty());
    REQUIRE(result->tokens);
    CHECK(result->tokens->client_id == "oaiapp_test");
    CHECK(result->tokens->subject == "subject-1");
    CHECK(result->tokens->email == "person@example.test");
    const auto exchanges = server.requests("/token");
    REQUIRE(exchanges.size() == 1);
    CHECK(exchanges[0].find("grant_type=authorization_code") != std::string::npos);
    CHECK(exchanges[0].find("client_id=oaiapp_test") != std::string::npos);
    CHECK(exchanges[0].find("code=test-code") != std::string::npos);
    CHECK(exchanges[0].find("client_secret") == std::string::npos);
    CHECK(exchanges[0].find("resource=https%3A%2F%2Fapi.openai.com%2Fv1") != std::string::npos);
    const auto verifier_pos = exchanges[0].find("code_verifier=");
    REQUIRE(verifier_pos != std::string::npos);
    const auto verifier_end = exchanges[0].find('&', verifier_pos);
    const auto verifier = exchanges[0].substr(verifier_pos + 14, verifier_end - verifier_pos - 14);
    CHECK(daedalus::pkce_s256_challenge(verifier) == query_param(*url, "code_challenge"));
}

TEST_CASE("OAuth callback rejects bad state before token exchange") {
    Server server;
    daedalus::ChatGptOAuthEndpoints endpoints;
    endpoints.token = server.endpoint("/token");
    endpoints.jwks = server.endpoint("/jwks");
    daedalus::ChatGptOAuthFlow flow(endpoints);
    daedalus::ChatGptSignInRequest sign_in;
    sign_in.host_id = "urn:uuid:host-1";
    auto url = flow.start(sign_in);
    REQUIRE(url);
    callback(query_param(*url, "redirect_uri"), "code=bad&state=wrong&client_id=oaiapp_bad");
    std::optional<daedalus::ChatGptOAuthResult> result;
    for (int i = 0; i < 100 && !result; ++i) {
        result = flow.take_result();
        if (!result) std::this_thread::sleep_for(10ms);
    }
    REQUIRE(result);
    CHECK(result->error.find("state") != std::string::npos);
    CHECK(server.requests("/token").empty());
}

TEST_CASE("ID token validation rejects tampering wrong audience and expiry") {
    RsaFixture rsa;
    const json claims = {{"iss", "https://issuer.test"}, {"aud", json::array({"other", "client"})},
        {"sub", "subject"}, {"nonce", "nonce"}, {"exp", 2000}};
    const auto jwt = rsa.sign(json{{"alg", "RS256"}, {"kid", "test-key"}}.dump(), claims.dump());
    auto valid = daedalus::validate_chatgpt_id_token(jwt, "client", "nonce", rsa.jwks.dump(), "https://issuer.test", 1000);
    const std::string validation_error = valid ? "" : valid.error();
    CAPTURE(validation_error);
    REQUIRE(valid);
    CHECK(valid->value("sub", "") == "subject");
    CHECK_FALSE(daedalus::validate_chatgpt_id_token(jwt + "x", "client", "nonce", rsa.jwks.dump(), "https://issuer.test", 1000));
    CHECK_FALSE(daedalus::validate_chatgpt_id_token(jwt, "wrong", "nonce", rsa.jwks.dump(), "https://issuer.test", 1000));
    CHECK_FALSE(daedalus::validate_chatgpt_id_token(jwt, "client", "wrong", rsa.jwks.dump(), "https://issuer.test", 1000));
    CHECK_FALSE(daedalus::validate_chatgpt_id_token(jwt, "client", "nonce", rsa.jwks.dump(), "https://issuer.test", 2000));
}

TEST_CASE("Credential records are owner-only and account mappings survive sign-out") {
    Scratch scratch;
    auto host = daedalus::ChatGptCredentials::ensure_host_id(scratch.path);
    REQUIRE(host);
    CHECK(host == daedalus::ChatGptCredentials::ensure_host_id(scratch.path));
    auto account = daedalus::ChatGptCredentials::create_account(scratch.path, sample_tokens(), *host);
    REQUIRE(account);
    CHECK(account->connected);
    CHECK(account->reference.starts_with(daedalus::kChatGptOAuthPrefix));
    struct stat info {};
    REQUIRE(::stat(account->account_path.c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0600);
    auto token_path = account->account_path;
    auto name = token_path.filename().string();
    token_path.replace_filename(name.substr(0, name.size() - 13) + ".tokens.json");
    REQUIRE(::stat(token_path.c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0600);
    auto loaded = daedalus::ChatGptCredentials::load_tokens(account->reference);
    REQUIRE(loaded);
    CHECK(loaded->refresh_token == "refresh-token");
    auto access = daedalus::ChatGptCredentials::access_token(account->reference);
    REQUIRE(access);
    CHECK(*access == "access-token");
    CHECK(daedalus::ChatGptCredentials::list_accounts(scratch.path).size() == 1);
    REQUIRE(::unlink(token_path.c_str()) == 0);
    auto warning = daedalus::ChatGptCredentials::sign_out(account->reference);
    REQUIRE(warning);
    CHECK(warning->empty());
    auto signed_out = daedalus::ChatGptCredentials::load_account(account->reference);
    REQUIRE(signed_out);
    CHECK_FALSE(signed_out->connected);
    CHECK(signed_out->client_id == "oaiapp_test");
    CHECK(signed_out->subject == "subject-1");
}

TEST_CASE("Expiring credentials rotate access and refresh tokens atomically") {
    Scratch scratch;
    Server server;
    daedalus::ChatGptOAuthEndpoints endpoints;
    endpoints.token = server.endpoint("/token");
    server.set("/token", {{"access_token", "new-access"}, {"refresh_token", "new-refresh"},
        {"token_type", "Bearer"}, {"expires_in", 3600}, {"earliest_refresh_at", 100}});
    auto tokens = sample_tokens();
    tokens.expires_at = std::time(nullptr) - 1;
    auto account = daedalus::ChatGptCredentials::create_account(scratch.path, tokens, "urn:uuid:test");
    REQUIRE(account);
    auto access = daedalus::ChatGptCredentials::access_token(account->reference, false, "", endpoints);
    REQUIRE(access);
    CHECK(*access == "new-access");
    auto stored = daedalus::ChatGptCredentials::load_tokens(account->reference);
    REQUIRE(stored);
    CHECK(stored->access_token == "new-access");
    CHECK(stored->refresh_token == "new-refresh");
    CHECK(stored->id_token == tokens.id_token); // The validated reauthorization hint survives.
    CHECK(stored->earliest_refresh_at == 100);
    const auto requests = server.requests("/token");
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].find("grant_type=refresh_token") != std::string::npos);
    CHECK(requests[0].find("refresh_token=refresh-token") != std::string::npos);
}

TEST_CASE("Concurrent 401 handlers reuse one rotation for the rejected token") {
    Scratch scratch;
    Server server;
    daedalus::ChatGptOAuthEndpoints endpoints;
    endpoints.token = server.endpoint("/token");
    server.set("/token", {{"access_token", "new-access"}, {"refresh_token", "new-refresh"},
        {"token_type", "Bearer"}, {"expires_in", 3600}});
    auto account = daedalus::ChatGptCredentials::create_account(scratch.path, sample_tokens(), "urn:uuid:test");
    REQUIRE(account);
    std::expected<std::string, std::string> first = std::unexpected("not run");
    std::expected<std::string, std::string> second = std::unexpected("not run");
    std::thread one([&] { first = daedalus::ChatGptCredentials::access_token(
        account->reference, true, "access-token", endpoints); });
    std::thread two([&] { second = daedalus::ChatGptCredentials::access_token(
        account->reference, true, "access-token", endpoints); });
    one.join();
    two.join();
    REQUIRE(first);
    REQUIRE(second);
    CHECK(*first == "new-access");
    CHECK(*second == "new-access");
    CHECK(server.requests("/token").size() == 1);
}

TEST_CASE("Earliest refresh time defers renewal and malformed rotation preserves old tokens") {
    Scratch scratch;
    Server server;
    daedalus::ChatGptOAuthEndpoints endpoints;
    endpoints.token = server.endpoint("/token");
    auto tokens = sample_tokens();
    tokens.expires_at = std::time(nullptr) - 1;
    tokens.earliest_refresh_at = std::time(nullptr) + 3600;
    auto account = daedalus::ChatGptCredentials::create_account(scratch.path, tokens, "urn:uuid:test");
    REQUIRE(account);
    auto deferred = daedalus::ChatGptCredentials::access_token(account->reference, false, "", endpoints);
    REQUIRE(deferred);
    CHECK(*deferred == "access-token");
    CHECK(server.requests("/token").empty());

    tokens.earliest_refresh_at = 0;
    REQUIRE(daedalus::ChatGptCredentials::save_tokens(account->reference, tokens));
    server.set("/token", {{"access_token", 42}, {"expires_in", "bad"}});
    auto malformed = daedalus::ChatGptCredentials::access_token(account->reference, false, "", endpoints);
    REQUIRE_FALSE(malformed);
    CHECK(malformed.error().find("invalid field types") != std::string::npos);
    auto stored = daedalus::ChatGptCredentials::load_tokens(account->reference);
    REQUIRE(stored);
    CHECK(stored->access_token == "access-token");
    CHECK(stored->refresh_token == "refresh-token");
}

TEST_CASE("Sign-out revokes the refresh token and retains only the account mapping") {
    Scratch scratch;
    Server server;
    daedalus::ChatGptOAuthEndpoints endpoints;
    endpoints.revoke = server.endpoint("/revoke");
    server.set("/revoke", json::object());
    auto account = daedalus::ChatGptCredentials::create_account(scratch.path, sample_tokens(), "urn:uuid:test");
    REQUIRE(account);
    auto warning = daedalus::ChatGptCredentials::sign_out(account->reference, endpoints);
    REQUIRE(warning);
    CHECK(warning->empty());
    const auto requests = server.requests("/revoke");
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].find("token=refresh-token") != std::string::npos);
    CHECK(requests[0].find("token_type_hint=refresh_token") != std::string::npos);
    CHECK(requests[0].find("client_id=oaiapp_test") != std::string::npos);
    auto mapped = daedalus::ChatGptCredentials::load_account(account->reference);
    REQUIRE(mapped);
    CHECK_FALSE(mapped->connected);
    CHECK(mapped->client_id == "oaiapp_test");
}


TEST_CASE("Provider provisioning stores only an opaque account reference") {
    Scratch scratch;
    auto account = daedalus::ChatGptCredentials::create_account(
        scratch.path, sample_tokens(), "urn:uuid:host");
    REQUIRE(account);
    auto store = daedalus::SettingsStore::for_home(scratch.path / "settings");
    auto provider = daedalus::upsert_chatgpt_provider(store, *account);
    REQUIRE(provider);
    CHECK(provider->name == "chatgpt-" + account->id);
    CHECK(provider->plugin == "openai-chatgpt");
    CHECK(provider->host == "https://api.openai.com");
    CHECK(provider->chat_endpoint == "/v1/responses");
    CHECK(provider->api_key == account->reference);
    CHECK(provider->api_key.find("access-token") == std::string::npos);
    CHECK(provider->api_key.find("refresh-token") == std::string::npos);
    auto saved = store.get_provider(provider->name);
    REQUIRE(saved);
    CHECK(saved->api_key == account->reference);

    auto different = sample_tokens();
    different.subject = "another-subject";
    CHECK_FALSE(daedalus::ChatGptCredentials::save_tokens(account->reference, different));
    different = sample_tokens();
    different.client_id = "oaiapp_another";
    CHECK_FALSE(daedalus::ChatGptCredentials::save_tokens(account->reference, different));
}

TEST_CASE("Malformed ID token field types return validation errors") {
    RsaFixture rsa;
    const json claims = {{"iss", "https://issuer.test"}, {"aud", "client"},
        {"sub", "subject"}, {"nonce", "nonce"}, {"exp", 2000}};
    const auto jwt = rsa.sign(json{{"alg", 7}, {"kid", "test-key"}}.dump(), claims.dump());
    auto result = daedalus::validate_chatgpt_id_token(
        jwt, "client", "nonce", rsa.jwks.dump(), "https://issuer.test", 1000);
    REQUIRE_FALSE(result);
    CHECK(result.error().find("invalid field types") != std::string::npos);
}
