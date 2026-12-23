#include <sys/wait.h>
#include "monkeybyte/backend/CliUpdates.h"
#include "monkeybyte/backend/WebFetch.h"

#include <workbench/CliAgents.h>
#include <glib.h>
#include <nlohmann/json.hpp>
#include <array>
#include <charconv>
#include <ctime>
#include <filesystem>
#include <optional>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

namespace monkeybyte::updates {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Version = std::array<unsigned, 3>;

std::optional<Version> parse(std::string_view text) {
    Version version{};
    for (size_t i = 0; i < version.size(); ++i) {
        if (i != 0) {
            if (!text.starts_with('.')) return {};
            text.remove_prefix(1);
        }
        auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), version[i]);
        if (ec != std::errc{}) return {};
        text.remove_prefix(end - text.data());
    }
    if (!text.empty()) return {};
    return version;
}

std::string executable(const char* name) {
    auto* found = g_find_program_in_path(name);
    std::string path = found ? found : "";
    g_free(found);
    // Ignore relative PATH entries for unattended probes.
    return fs::path(path).is_absolute() ? path : "";
}

// No shell, terminal input or project working directory. Bound both probes
// and installs, including a child that ignores SIGTERM.
bool run(std::vector<std::string> args, std::string* output = nullptr,
         const char* limit = "300s", bool* timed_out = nullptr) {
    std::vector<char*> argv;
    args.insert(args.begin(), {"/usr/bin/timeout", "-k", "5s", limit});
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    char* out = nullptr;
    int status = -1;
    auto flags = GSpawnFlags(G_SPAWN_STDERR_TO_DEV_NULL |
                             (output ? 0 : G_SPAWN_STDOUT_TO_DEV_NULL));
    bool ok = g_spawn_sync(g_get_home_dir(), argv.data(), nullptr, flags, nullptr, nullptr,
                           output ? &out : nullptr, nullptr, &status, nullptr);
    if (out) {
        *output = g_strstrip(out);
        g_free(out);
    }
    if (timed_out) *timed_out = ok && WIFEXITED(status) && WEXITSTATUS(status) == 124;
    return ok && status == 0;
}

std::string probe(const Tool& tool) {
    std::string value;
    if (!run({tool.path, "--version"}, &value, "6s")) return {};
    constexpr std::string_view prefix = "codex-cli ";
    if (value.starts_with(prefix)) value.erase(0, prefix.size());
    if (value.starts_with('v')) value.erase(0, 1);
    return parse(value) ? value : "";
}

std::string release(const std::string& id) {
    auto response = WebFetch::get(id == "opencode"
        ? "https://registry.npmjs.org/opencode-ai/latest" : id == "codex"
        ? "https://registry.npmjs.org/@openai%2fcodex/latest"
        : "https://code.kimi.ai/kimi-code/latest");
    if (!response || response->status != 200 || !response->final_url.starts_with("https://"))
        return {};
    auto& value = response->body;
    if (id == "codex" || id == "opencode") {
        auto data = Json::parse(value, nullptr, false);
        if (!data.is_object() || !data["version"].is_string()) return {};
        value = data.at("version").get<std::string>();
    }
    value.erase(value.find_last_not_of(" \r\n\t") + 1);
    return parse(value) ? value : "";
}
} // namespace

bool newer(const std::string& latest, const std::string& installed) {
    auto a = parse(latest), b = parse(installed);
    return a && b && *a > *b;
}

bool Tool::available() const { return newer(latest, installed); }

bool fresh_cache(const std::string& cache) {
    auto data = Json::parse(cache, nullptr, false);
    const auto now = std::time(nullptr);
    return data.is_object() && data["time"].is_number_integer() &&
           data["time"] <= now && data["time"] > now - 86400;
}

std::vector<Tool> check(const std::string& cache) {
    auto data = Json::parse(cache, nullptr, false);
    const bool fresh = fresh_cache(cache);
    std::vector<Tool> tools;
    for (const auto& driver : workbench::cli_agents) {
        if (driver.protocol == workbench::Protocol::Icarus)
            continue;
        Tool tool{};
        tool.id = driver.id;
        tool.label = driver.label;
        tool.path = executable(driver.command);
        if (tool.path.empty()) {
            tool.message = "Not installed";
        } else if ((tool.installed = probe(tool)).empty()) {
            tool.message = "Couldn’t read installed version";
        } else {
            if (fresh && data[tool.id].is_string()) tool.latest = data[tool.id].get<std::string>();
            if (!parse(tool.latest)) tool.latest = release(tool.id);
            if (tool.latest.empty()) tool.message = "Couldn’t check for updates";
            else if (!tool.available()) tool.message = "Up to date";
        }
        tools.push_back(std::move(tool));
    }
    return tools;
}

std::string cache_versions(const std::vector<Tool>& tools) {
    Json data = {{"time", std::time(nullptr)}};
    for (const auto& tool : tools)
        if (parse(tool.latest)) data[tool.id] = tool.latest;
    return data.dump();
}

namespace {
fs::path user_bin() { return fs::path(g_get_home_dir()) / ".local/bin"; }

fs::path npm_prefix(const Tool& tool) {
    if (tool.id != "codex" && tool.id != "opencode") return {};
    const auto prefix = fs::path(tool.path).parent_path().parent_path();
    std::error_code ec;
    const auto entry = tool.id == "opencode" ? "lib/node_modules/opencode-ai/bin/opencode.exe"
                                              : "lib/node_modules/@openai/codex/bin/codex.js";
    return fs::equivalent(tool.path, prefix / entry, ec)
        ? prefix : fs::path{};
}

struct Release {
    std::string url, digest, member;
};

// Fetch standalone Linux binaries so fresh desktops need no Node or Python
// package manager. Never execute a downloaded installation script.
std::optional<Release> asset(const std::string& id, const std::string& version) {
#if defined(__aarch64__)
    const std::string rust = "aarch64", kimi = "linux-arm64";
#elif defined(__x86_64__)
    const std::string rust = "x86_64", kimi = "linux-x64";
#else
    const std::string rust, kimi;
    return {};
#endif
    if (!parse(version)) return {};
    const std::string base = "https://code.kimi.ai/kimi-code/binaries/" + version + "/";
    const std::string tag = "rust-v" + version;
    auto response = WebFetch::get(id == "kimi" ? base + "manifest.json"
        : "https://api.github.com/repos/openai/codex/releases/tags/" + tag);
    if (!response || response->status != 200 || !response->final_url.starts_with("https://")) return {};
    auto data = Json::parse(response->body, nullptr, false);
    if (!data.is_object()) return {};
    if (id == "kimi") {
        if (data["version"] != version || !data["platforms"].is_object()) return {};
        auto& entry = data["platforms"][kimi];
        const std::string file = "kimi-code-" + kimi;
        if (!entry.is_object() || entry["filename"] != file || !entry["checksum"].is_string()) return {};
        return Release{base + file, entry["checksum"].get<std::string>(), ""};
    }
    const auto member = "codex-" + rust + "-unknown-linux-musl";
    const auto file = member + ".tar.gz";
    if (data["tag_name"] != tag || !data["assets"].is_array()) return {};
    for (auto& entry : data["assets"]) {
        if (!entry.is_object() || entry["name"] != file || !entry["digest"].is_string()) continue;
        auto digest = entry["digest"].get<std::string>();
        if (digest.starts_with("sha256:"))
            return Release{"https://github.com/openai/codex/releases/download/" + tag + "/" + file,
                           digest.substr(7), member};
    }
    return {};
}

void standalone(Tool& tool, bool replace, const std::function<void()>& verifying = {}) {
    const auto version = release(tool.id);
    const auto source = asset(tool.id, version);
    if (!source || source->digest.size() != 64 || (replace && !newer(version, tool.installed))) {
        tool.message = "Couldn’t resolve a compatible release. Check again later.";
        return;
    }
    std::error_code ec;
    fs::create_directories(user_bin(), ec);
    auto pattern = (user_bin() / ".mb-cli-XXXXXX").string();
    if (ec || !g_mkdtemp(pattern.data())) {
        tool.message = "Couldn’t create a temporary installation directory.";
        return;
    }
    struct Stage {
        fs::path dir;
        ~Stage() { std::error_code ignored; fs::remove_all(dir, ignored); }
    } stage{pattern};
    const auto download = (stage.dir / "download").string();
    bool timed_out = false;
    if (!run({"/usr/bin/curl", "-q", "--proto", "=https", "--proto-redir", "=https", "-fsSL",
              "--connect-timeout", "30", "--speed-limit", "1", "--speed-time", "120",
              "--retry", "2", "-o", download, source->url}, nullptr, "30m", &timed_out)) {
        tool.message = timed_out ? "Download timed out after 30 minutes. Try again."
                                 : "Download failed. Check your connection and that curl is installed.";
        return;
    }
    if (verifying) verifying();
    std::string hash;
    if (!run({"/usr/bin/sha256sum", download}, &hash) || !hash.starts_with(source->digest + " ")) {
        tool.message = "Download checksum mismatch. Nothing was installed.";
        return;
    }
    Tool candidate = tool;
    candidate.path = download;
    if (!source->member.empty()) {
        if (!run({"/usr/bin/tar", "-xzf", download, "-C", pattern, "--", source->member})) {
            tool.message = "Couldn’t extract the Codex binary.";
            return;
        }
        candidate.path = stage.dir / source->member;
    }
    const auto dest = user_bin() / tool.id;
    if (!fs::is_regular_file(fs::symlink_status(candidate.path, ec)) ||
        chmod(candidate.path.c_str(), 0755) != 0 || probe(candidate) != version) {
        tool.message = "The downloaded CLI failed its version check.";
        return;
    }
    if (replace) {
        if (dest != tool.path || !can_remove(tool) || probe(tool) != tool.installed) {
            tool.message = "Installation changed. Check again.";
            return;
        }
        fs::rename(candidate.path, dest, ec);
    } else {
        // Atomic no-clobber publish, including a concurrent install or broken symlink.
        fs::create_hard_link(candidate.path, dest, ec);
    }
    if (ec) {
        tool.message = "Couldn’t write " + dest.string() + ". Check permissions or an existing file.";
        return;
    }
    tool.path = dest;
    if (probe(tool) != version) {
        tool.message = "Couldn’t verify the installed executable. Check CLI versions again.";
        return;
    }
    tool.installed = version;
    tool.message = replace ? "Updated · restart MonkeyByte to use it" : "Installed";
}
} // namespace

Tool package(const std::string& id) {
    Tool tool{};
    if (id != "codex" && id != "kimi" && id != "opencode") return tool;
    tool.id = id;
    tool.label = workbench::cli_agent(id)->label;
    tool.path = executable(id.c_str());
    return tool;
}

bool can_remove(const Tool& tool) {
    if (tool.id != "codex" && tool.id != "kimi" && tool.id != "opencode") return false;
    if (tool.id == "opencode") return npm_prefix(tool) == user_bin().parent_path();
    const auto local = user_bin() / tool.id;
    if (tool.path != local && !(tool.id == "kimi" &&
        tool.path == fs::path(g_get_home_dir()) / ".kimi-code/bin/kimi")) return false;
    struct stat st{};
    if (lstat(tool.path.c_str(), &st) || st.st_uid != getuid()) return false;
    if (S_ISLNK(st.st_mode)) return !npm_prefix(tool).empty();
    if (!S_ISREG(st.st_mode)) return false;
    char magic[4]{};
    return std::ifstream(tool.path, std::ios::binary).read(magic, 4) &&
           std::string_view(magic, 4) == "\x7f" "ELF";
}

void change_installation(Tool& tool) {
    if (tool.id != "codex" && tool.id != "kimi" && tool.id != "opencode") return;
    if (package(tool.id).path != tool.path) {
        tool.message = "Installation changed. Reopen CLI Agents.";
        return;
    }
    if (tool.path.empty()) {
        if (tool.id == "opencode") {
            const auto npm = executable("npm");
            if (npm.empty()) {
                tool.message = "Install Node.js and npm to install OpenCode.";
                return;
            }
            const auto prefix = user_bin().parent_path();
            if (fs::exists(fs::symlink_status(user_bin() / tool.id)) ||
                !run({npm, "install", "--global", "--prefix", prefix, "opencode-ai@latest"}, nullptr, "30m")) {
                tool.message = "OpenCode installation failed. Check npm and your connection.";
                return;
            }
            tool.path = executable("opencode");
            if (!tool.path.empty()) tool.installed = probe(tool);
            tool.message = tool.installed.empty() ? "Couldn’t verify OpenCode installation." : "Installed";
            return;
        }
        standalone(tool, false);
        return;
    }
    if (!can_remove(tool) || probe(tool).empty()) {
        tool.message = "Use the original package manager to uninstall this copy.";
        return;
    }
    const auto prefix = npm_prefix(tool);
    std::error_code ec;
    bool removed = prefix.empty() ? fs::remove(tool.path, ec) :
        run({executable("npm"), "uninstall", "--global", "--prefix", prefix.string(),
             "--ignore-scripts", tool.id == "opencode" ? "opencode-ai" : "@openai/codex"});
    if (!removed || fs::exists(tool.path, ec)) {
        tool.message = "Uninstall failed. Check permissions or use the original package manager.";
        return;
    }
    tool.path = executable(tool.id.c_str());
    tool.message = tool.path.empty() ? "Uninstalled. Your settings and history were kept."
                                     : "Removed. Another copy is available at " + tool.path;
}

bool update(Tool& tool, const std::function<void()>& verifying) {
    if (!tool.available()) return false;
    if (executable(tool.id.c_str()) != tool.path || probe(tool) != tool.installed) {
        tool.message = "Installation changed. Check again.";
        return false;
    }
    const auto prefix = npm_prefix(tool);
    std::vector<std::string> args;
    if (!prefix.empty()) {
        // npm's default prefix can differ from the one MonkeyByte uses.
        auto npm = executable("npm");
        if (npm.empty()) {
            tool.message = "npm is required to update this installation.";
            return false;
        }
        args = {npm, "install", "--global", "--prefix", prefix.string(),
                tool.id == "opencode" ? "opencode-ai@latest" : "@openai/codex@latest"};
    } else if (tool.id == "opencode") {
        tool.message = "Update this OpenCode installation with its original package manager.";
        return false;
    } else if (tool.path == user_bin() / tool.id && can_remove(tool)) {
        const auto previous = tool.installed;
        standalone(tool, true, verifying);
        return newer(tool.installed, previous) && !tool.available();
    } else if (tool.id == "kimi") {
        args = {tool.path, "upgrade", "--yes"};
    } else if (tool.id == "codex") {
        args = {tool.path, "update"};
    } else return false;
    bool timed_out = false;
    const bool ok = run(std::move(args), nullptr, "30m", &timed_out);
    if (verifying) verifying();
    auto actual = probe(tool);
    if (!actual.empty()) tool.installed = actual;
    const bool verified = ok && !actual.empty() && !tool.available();
    if (verified)
        tool.message = "Updated · restart MonkeyByte to use it";
    else if (timed_out)
        tool.message = "Updater timed out after 30 minutes. Check CLI versions again.";
    else if (ok && !actual.empty())
        tool.message = "Installed version is still below " + tool.latest + ". Try again.";
    else
        tool.message = "Update not verified. Check permissions or update manually.";
    return verified;
}

} // namespace monkeybyte::updates
