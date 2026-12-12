// SPDX-License-Identifier: BSL-1.0
#include "daedalus/ChatGptCredentials.h"

#include <array>
#include <chrono>
#include <fstream>
#include <mutex>
#include <system_error>
#include <thread>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "api/HttpSession.h"

namespace daedalus {
namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

struct AccountMetadata {
    std::string id;
    std::string client_id;
    std::string subject;
    std::string email;
    std::string host_id;
};

std::expected<fs::path, std::string> account_path(std::string_view reference) {
    if (!reference.starts_with(kChatGptOAuthPrefix)) {
        return std::unexpected("Not a ChatGPT OAuth credential reference");
    }
    fs::path path{std::string(reference.substr(kChatGptOAuthPrefix.size()))};
    if (!path.is_absolute() || path.filename().string().size() < 16 ||
        !path.filename().string().ends_with(".account.json")) {
        return std::unexpected("ChatGPT OAuth credential reference is invalid");
    }
    return path;
}

fs::path tokens_path(const fs::path& account) {
    auto value = account.string();
    const auto suffix = std::string(".account.json");
    value.replace(value.size() - suffix.size(), suffix.size(), ".tokens.json");
    return fs::path(value);
}

std::string metadata_json(const AccountMetadata& account) {
    return json{{"version", 1}, {"id", account.id}, {"client_id", account.client_id},
        {"subject", account.subject}, {"email", account.email},
        {"host_id", account.host_id}}.dump();
}

std::expected<AccountMetadata, std::string> parse_metadata(std::string_view text) {
    try {
        const auto body = json::parse(text);
        AccountMetadata out{body.at("id").get<std::string>(), body.at("client_id").get<std::string>(),
            body.at("subject").get<std::string>(), body.value("email", ""),
            body.at("host_id").get<std::string>()};
        if (out.id.empty() || out.client_id.empty() || out.subject.empty() || out.host_id.empty()) {
            return std::unexpected("ChatGPT account mapping is incomplete");
        }
        return out;
    } catch (const std::exception&) {
        return std::unexpected("ChatGPT account mapping is invalid");
    }
}

std::expected<std::string, std::string> read_secret_file(const fs::path& path) {
#ifdef _WIN32
    std::ifstream input(path, std::ios::binary);
    if (!input) return std::unexpected("ChatGPT credential file could not be opened");
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return std::unexpected("ChatGPT credential file could not be opened");
    struct stat info {};
    std::string out;
    std::array<char, 4096> buffer{};
    bool okay = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && (info.st_mode & 077) == 0;
    while (okay) {
        const auto count = ::read(fd, buffer.data(), buffer.size());
        if (count == 0) break;
        if (count < 0) { okay = false; break; }
        out.append(buffer.data(), static_cast<std::size_t>(count));
        if (out.size() > 4 * 1024 * 1024) { okay = false; break; }
    }
    ::close(fd);
    if (!okay) return std::unexpected("ChatGPT credential file is unsafe or unreadable (required mode: 0600)");
    return out;
#endif
}

std::expected<void, std::string> write_private_atomic(const fs::path& path, std::string_view text) {
#ifdef _WIN32
    (void)path; (void)text;
    return std::unexpected("ChatGPT credential storage is not implemented on Windows yet");
#else
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) return std::unexpected("Could not create the ChatGPT credential directory");
    ::chmod(path.parent_path().c_str(), 0700);
    const auto temporary = path.parent_path() / ("." + path.filename().string() + ".tmp-" + random_urlsafe_token(9));
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return std::unexpected("Could not create a private ChatGPT credential file");
    std::size_t written = 0;
    bool okay = true;
    while (written < text.size()) {
        const auto count = ::write(fd, text.data() + written, text.size() - written);
        if (count <= 0) { okay = false; break; }
        written += static_cast<std::size_t>(count);
    }
    if (::fsync(fd) != 0) okay = false;
    if (::close(fd) != 0) okay = false;
    if (okay && ::rename(temporary.c_str(), path.c_str()) != 0) okay = false;
    if (!okay) {
        ::unlink(temporary.c_str());
        return std::unexpected("Could not write the ChatGPT credential file atomically");
    }
    return {};
#endif
}

class CredentialLock {
public:
    explicit CredentialLock(const fs::path& account) {
#ifndef _WIN32
        auto path = tokens_path(account);
        path += ".lock";
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd_ >= 0 && ::flock(fd_, LOCK_EX) == 0) locked_ = true;
#endif
    }
    ~CredentialLock() {
#ifndef _WIN32
        if (fd_ >= 0) {
            if (locked_) ::flock(fd_, LOCK_UN);
            ::close(fd_);
        }
#endif
    }
    bool locked() const { return locked_; }
private:
    int fd_ = -1;
    bool locked_ = false;
};

std::expected<ChatGptTokenRecord, std::string> load_unlocked(const fs::path& path) {
    auto text = read_secret_file(tokens_path(path));
    if (!text) return std::unexpected(text.error());
    return chatgpt_tokens_from_json(*text);
}

} // namespace

std::expected<std::string, std::string> ChatGptCredentials::ensure_host_id(
    const fs::path& settings_root) {
    const auto path = settings_root / "chatgpt" / "host-id";
    if (auto existing = read_secret_file(path)) {
        if (!existing->empty()) return *existing;
    }
    const auto host_id = random_uuid_urn();
    auto saved = write_private_atomic(path, host_id);
    if (!saved) return std::unexpected(saved.error());
    return host_id;
}

std::expected<ChatGptAccount, std::string> ChatGptCredentials::create_account(
    const fs::path& settings_root, const ChatGptTokenRecord& tokens,
    std::string_view host_id) {
    AccountMetadata metadata{random_urlsafe_token(12), tokens.client_id, tokens.subject,
        tokens.email, std::string(host_id)};
    const auto path = settings_root / "chatgpt" / "accounts" / (metadata.id + ".account.json");
    const std::string reference = std::string(kChatGptOAuthPrefix) + path.string();
    auto saved = write_private_atomic(path, metadata_json(metadata));
    if (!saved) return std::unexpected(saved.error());
    saved = write_private_atomic(tokens_path(path), chatgpt_tokens_to_json(tokens));
    if (!saved) {
        std::error_code ec;
        fs::remove(path, ec);
        return std::unexpected(saved.error());
    }
    return ChatGptAccount{metadata.id, reference, metadata.client_id, metadata.subject,
        metadata.email, metadata.host_id, path, true};
}

std::expected<ChatGptAccount, std::string> ChatGptCredentials::load_account(
    std::string_view reference) {
    auto path = account_path(reference);
    if (!path) return std::unexpected(path.error());
    auto text = read_secret_file(*path);
    if (!text) return std::unexpected(text.error());
    auto metadata = parse_metadata(*text);
    if (!metadata) return std::unexpected(metadata.error());
    std::error_code ec;
    const bool connected = fs::is_regular_file(tokens_path(*path), ec) && !ec;
    return ChatGptAccount{metadata->id, std::string(reference), metadata->client_id,
        metadata->subject, metadata->email, metadata->host_id, *path, connected};
}

std::vector<ChatGptAccount> ChatGptCredentials::list_accounts(const fs::path& settings_root) {
    std::vector<ChatGptAccount> out;
    std::error_code ec;
    const auto directory = settings_root / "chatgpt" / "accounts";
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->path().filename().string().ends_with(".account.json")) continue;
        auto account = load_account(std::string(kChatGptOAuthPrefix) + it->path().string());
        if (account) out.push_back(std::move(*account));
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    return out;
}

std::expected<void, std::string> ChatGptCredentials::save_tokens(
    std::string_view reference, const ChatGptTokenRecord& tokens) {
    auto account = load_account(reference);
    if (!account) return std::unexpected(account.error());
    if (account->client_id != tokens.client_id || account->subject != tokens.subject) {
        return std::unexpected("Refusing to mix ChatGPT account registrations or identities");
    }
    CredentialLock lock(account->account_path);
    if (!lock.locked()) return std::unexpected("Could not lock the ChatGPT credential");
    return write_private_atomic(tokens_path(account->account_path), chatgpt_tokens_to_json(tokens));
}

std::expected<ChatGptTokenRecord, std::string> ChatGptCredentials::load_tokens(
    std::string_view reference) {
    auto path = account_path(reference);
    if (!path) return std::unexpected(path.error());
    CredentialLock lock(*path);
    if (!lock.locked()) return std::unexpected("Could not lock the ChatGPT credential");
    return load_unlocked(*path);
}

std::expected<std::string, std::string> ChatGptCredentials::access_token(
    std::string_view reference, bool force_refresh,
    std::string_view rejected_access_token,
    const ChatGptOAuthEndpoints& endpoints) {
    auto account = load_account(reference);
    if (!account) return std::unexpected(account.error());
    CredentialLock lock(account->account_path);
    if (!lock.locked()) return std::unexpected("Could not lock the ChatGPT credential");
    auto tokens = load_unlocked(account->account_path);
    if (!tokens) return std::unexpected("ChatGPT is signed out or its credentials are unreadable; use Continue with ChatGPT");
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const bool another_process_refreshed = force_refresh &&
        !rejected_access_token.empty() && tokens->access_token != rejected_access_token;
    const bool near_expiry = tokens->expires_at <= now + 60 &&
        (tokens->earliest_refresh_at <= 0 || tokens->earliest_refresh_at <= now);
    if (!another_process_refreshed && (force_refresh || near_expiry)) {
        auto refreshed = refresh_chatgpt_tokens(*tokens, endpoints);
        if (!refreshed) return std::unexpected(refreshed.error());
        if (refreshed->client_id != account->client_id || refreshed->subject != account->subject) {
            return std::unexpected("ChatGPT refresh changed the registered account identity");
        }
        auto saved = write_private_atomic(tokens_path(account->account_path), chatgpt_tokens_to_json(*refreshed));
        if (!saved) return std::unexpected(saved.error());
        tokens = std::move(refreshed);
    }
    return tokens->access_token;
}

std::expected<std::string, std::string> ChatGptCredentials::sign_out(
    std::string_view reference, const ChatGptOAuthEndpoints& endpoints) {
    auto account = load_account(reference);
    if (!account) return std::unexpected(account.error());
    CredentialLock lock(account->account_path);
    if (!lock.locked()) return std::unexpected("Could not lock the ChatGPT credential");
    auto tokens = load_unlocked(account->account_path);
    bool confirmed = false;
    if (tokens) {
        for (int attempt = 0; attempt < 3 && !confirmed; ++attempt) {
            net::HttpRequest request;
            request.url = endpoints.revoke;
            request.method = "POST";
            request.timeout_seconds = 15;
            request.user_agent = "MonkeyByte/1.0";
            request.headers = {"Content-Type: application/x-www-form-urlencoded"};
            request.body = oauth_form_encode({{"token", tokens->refresh_token},
                {"token_type_hint", "refresh_token"}, {"client_id", account->client_id}});
            auto response = net::HttpSession::get_instance().submit(request).get();
            confirmed = response && response->status_code == 200;
            if (!confirmed && attempt < 2) std::this_thread::sleep_for(std::chrono::milliseconds(250 * (attempt + 1)));
        }
    } else {
        confirmed = true; // Already locally signed out.
    }
    std::error_code ec;
    fs::remove(tokens_path(account->account_path), ec);
    if (ec) return std::unexpected("Could not clear the local ChatGPT tokens");
    if (!confirmed) return std::string("Signed out locally, but OpenAI did not confirm remote revocation. You can disconnect MonkeyByte in ChatGPT Settings.");
    return std::string();
}

} // namespace daedalus
