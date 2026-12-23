// Unit tests for MonkeyByte core logic (no GTK main loop required).
// Simple assert-based runner (design §14: tests for WorkspaceTree, Markdown,
// SettingsStore, FileService).

#include <workbench/Goals.h>
#include "monkeybyte/Version.h"
#include "monkeybyte/ui/CliUpdateWindow.h"
#include "monkeybyte/backend/VaultBroker.h"
#include "monkeybyte/backend/FileService.h"
#include "monkeybyte/backend/GitService.h"
#include "monkeybyte/backend/AudioEngine.h"
#include "monkeybyte/backend/FileKind.h"
#include "monkeybyte/backend/FileTemplates.h"
#include "monkeybyte/backend/ChimpFlowClient.h"
#include "monkeybyte/backend/HtmlToText.h"
#include "monkeybyte/backend/MarkdownToHtml.h"
#include "monkeybyte/backend/McpBridge.h"
#include "monkeybyte/backend/ModelBridge.h"
#include "monkeybyte/backend/ProjectTypes.h"
#include "monkeybyte/backend/SearchService.h"
#include "monkeybyte/backend/Wav.h"
#include "monkeybyte/backend/SettingsStore.h"
#include "monkeybyte/backend/SpeechStream.h"
#include "monkeybyte/backend/VoiceService.h"
#include "monkeybyte/backend/SkillDiscovery.h"
#include "monkeybyte/tree/WorkspaceTree.h"
#include "monkeybyte/ui/ActivityBar.h"
#include "monkeybyte/ui/StatusBar.h"
#include "monkeybyte/ui/FileIcons.h"
#include "monkeybyte/ui/theme/ThemeManager.h"
#include "monkeybyte/ui/HtmlView.h"
#include "monkeybyte/ui/chat/AppUiTool.h"
#include "monkeybyte/ui/chat/ChatDrainPolicy.h"
#include "monkeybyte/ui/chat/ConversationModel.h"
#include "monkeybyte/ui/chat/Markdown.h"
#include "monkeybyte/ui/chat/ScrollPin.h"
#include "monkeybyte/ui/chat/ToolResultPolicy.h"

#include <gdkmm/display.h>
#include <gtkmm/application.h>
#include <gtkmm/box.h>
#include <gtkmm/icontheme.h>
#include <gtkmm/window.h>
#include <gio/gio.h>
#include <initializer_list>
#include <giomm/init.h>
#include <glibmm/init.h>

#include <workbench/settings.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <glibmm/main.h>
#include <fstream>
#include <iostream>
#include <string>
#include <limits>
#include <memory>
#include <thread>
#include <unordered_set>

namespace {

int failures = 0;

void check(bool cond, const std::string& name) {
    if (cond) {
        std::cout << "  ok: " << name << '\n';
    } else {
        std::cerr << "FAIL: " << name << '\n';
        ++failures;
    }
}

namespace fs = std::filesystem;

fs::path make_temp_dir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("monkeybyte_test_" + name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

void test_git_service() {
    std::cout << "GitService\n";
    const auto dir = make_temp_dir("git_service Lee's repo");
    const auto remote = dir / "remote.git";
    const auto local = dir / "local";
    const auto other = dir / "other";
    const auto unlinked = dir / "unlinked";

    // Pass paths verbatim, including whitespace and shell metacharacters.
    const auto git = [](const fs::path& repo, std::initializer_list<const char*> args) {
        std::vector<const char*> argv{"git", "-c", "maintenance.auto=false",
                                      "-c", "gc.auto=0", "-C", repo.c_str()};
        argv.insert(argv.end(), args);
        argv.push_back(nullptr);
        auto* proc = g_subprocess_newv(argv.data(), static_cast<GSubprocessFlags>(
            G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE), nullptr);
        if (!proc) return false;
        const bool ok = g_subprocess_wait_check(proc, nullptr, nullptr);
        g_object_unref(proc);
        return ok;
    };
    const auto write = [](const fs::path& path, const std::string& text) {
        std::ofstream out(path);
        out << text;
    };
    const auto configure_identity = [&](const fs::path& repo) {
        return git(repo, {"config", "user.name", "MonkeyByte Test"}) &&
               git(repo, {"config", "user.email", "monkeybyte@localhost"});
    };

    check(!monkeybyte::GitService::status(dir).is_repo,
          "plain directory is not a git repository");
    check(git(dir, {"init", "--bare", "--initial-branch=main", remote.c_str()}) &&
              git(remote, {"config", "maintenance.auto", "false"}) &&
              git(remote, {"config", "gc.auto", "0"}),
          "create bare remote without automatic maintenance");
    check(git(dir, {"init", "--initial-branch=main", local.c_str()}),
          "create local repository");
    check(configure_identity(local), "configure local git identity");
    write(local / "tracked.txt", "initial\n");
    check(git(local, {"add", "tracked.txt"}) &&
              git(local, {"commit", "-m", "Initial commit"}) &&
              git(local, {"remote", "add", "origin", remote.c_str()}) &&
              git(local, {"push", "-u", "origin", "main"}),
          "publish initial main branch");

    check(git(local, {"branch", "feature/local"}) &&
              git(local, {"remote", "set-head", "origin", "main"}),
          "create a local branch and symbolic remote HEAD");
    auto status = monkeybyte::GitService::status(local);
    check(status.is_repo && status.branch == "main",
          "read repository and branch");
    check(status.upstream == "origin/main" && status.divergence_valid,
          "read configured upstream");
    check(status.ahead == 0 && status.behind == 0 && status.changes.empty(),
          "newly pushed branch is synchronized and clean");
    check(monkeybyte::format_git_status(status) ==
              "main · origin/main · up to date",
          "format synchronized status-bar label");

    check(git(dir, {"clone", remote.c_str(), other.c_str()}) &&
              configure_identity(other),
          "clone second repository");
    write(other / "remote.txt", "remote\n");
    check(git(other, {"add", "remote.txt"}) &&
              git(other, {"commit", "-m", "Remote commit"}) &&
              git(other, {"push", "origin", "main", "HEAD:refs/heads/devel"}),
          "push a commit from the second clone");

    status = monkeybyte::GitService::status(local);
    check(status.behind == 0,
          "local-only status does not fetch on every poll");
    // Git's automatic post-fetch maintenance deliberately detaches itself.
    // Trace the real fetch to ensure this UI poller never leaves that orphan
    // behind (notably permanent under a non-reaping container PID 1).
    const auto trace_path = dir / "fetch.trace";
    const char* old_trace = std::getenv("GIT_TRACE");
    const std::string saved_trace = old_trace ? old_trace : "";
    setenv("GIT_TRACE", trace_path.c_str(), 1);
    const bool fetched = monkeybyte::GitService::fetch_upstream(local);
    if (old_trace)
        setenv("GIT_TRACE", saved_trace.c_str(), 1);
    else
        unsetenv("GIT_TRACE");
    check(fetched, "fetch upstream tracking refs");
    std::ifstream trace_file(trace_path);
    const std::string trace((std::istreambuf_iterator<char>(trace_file)),
                            std::istreambuf_iterator<char>());
    check(trace.find("maintenance run --auto") == std::string::npos,
          "fetch does not spawn detached automatic maintenance");
    status = monkeybyte::GitService::status(local);
    check(!status.branches_loaded, "ordinary status skips branch enumeration");
    status = monkeybyte::GitService::status(local, true);
    check(status.branches_loaded && !status.detached && status.branch == "main" &&
              status.local_branches == std::vector<std::string>{"feature/local", "main"} &&
              status.remote_branches == std::vector<std::string>{"origin/devel", "origin/main"},
          "include remote-only devel and nested local branch, omit symbolic origin/HEAD");
    check(status.ahead == 0 && status.behind == 1,
          "remote commit is reported as incoming");
    check(monkeybyte::format_git_status(status) ==
              "main · origin/main · ↓1",
          "format remote-ahead status-bar label");

    write(local / "local.txt", "local\n");
    check(git(local, {"add", "local.txt"}) && git(local, {"commit", "-m", "Local commit"}),
          "create a divergent local commit");
    write(local / "tracked.txt", "initial\ndirty\n");
    status = monkeybyte::GitService::status(local);
    check(status.ahead == 1 && status.behind == 1,
          "diverged branch reports both directions");
    check(status.changes.size() == 1 && status.changes[0].status == 'M',
          "working-tree change is retained with tracking information");
    check(monkeybyte::format_git_status(status) ==
              "main · origin/main · ↓1 · ↑1 · 1 change",
          "format diverged status-bar label");
    const auto tooltip = monkeybyte::format_git_tooltip(status);
    check(tooltip.find("Remote ahead: 1 commit (incoming)") != std::string::npos &&
              tooltip.find("Local ahead: 1 commit (outgoing)") != std::string::npos,
          "tooltip explains incoming and outgoing arrows");

    check(git(dir, {"init", "--initial-branch=main", unlinked.c_str()}) &&
              configure_identity(unlinked),
          "create repository without an upstream");
    status = monkeybyte::GitService::status(unlinked, true);
    check(!status.detached && status.branch == "main" && status.branches_loaded &&
              status.local_branches.empty(), "unborn branch is still current");
    write(unlinked / "file.txt", "content\n");
    check(git(unlinked, {"add", "file.txt"}) && git(unlinked, {"commit", "-m", "Local only"}),
          "commit branch without an upstream");
    status = monkeybyte::GitService::status(unlinked);
    check(status.upstream.empty() && !status.divergence_valid,
          "branch without upstream has no misleading zero counts");
    check(!monkeybyte::GitService::fetch_upstream(unlinked),
          "fetch is a no-op without an upstream");
    check(monkeybyte::format_git_status(status) == "main · no upstream",
          "format missing-upstream status-bar label");
    check(git(unlinked, {"switch", "--detach"}), "detach HEAD");
    status = monkeybyte::GitService::status(unlinked, true);
    check(status.detached && !status.branch.empty() && status.remote_branches.empty() &&
              status.local_branches == std::vector<std::string>{"main"},
          "detached checkout retains local branches without marking one current");

    fs::remove_all(dir);
}

// ── FileKind (Plan.md — system file associations) ───────────────────
void test_file_kind() {
    std::cout << "FileKind\n";
    const auto dir = make_temp_dir("filekind");

    const auto write = [&](const std::string& name, const std::string& data) {
        const fs::path p = dir / name;
        std::ofstream f(p, std::ios::binary);
        f << data;
        f.close();
        return p.string();
    };

    check(monkeybyte::is_text_like_file(write("a.txt", "hello world\n")),
          "plain .txt is text-like");
    check(monkeybyte::is_text_like_file(write("b.md", "# Title\n")),
          ".md is text-like");
    check(monkeybyte::is_text_like_file(write("empty", "")),
          "empty file is text-like");

    const std::string bin = std::string("RIFF", 4) + std::string(1, '\0') +
                            std::string(100, '\x01');
    check(!monkeybyte::is_text_like_file(write("c.bin", bin)),
          "binary with NULs is not text-like");
    check(monkeybyte::is_text_like_file(write("d.monkeybyteext", "plain text\n")),
          "unknown extension with text content is text-like");
    check(!monkeybyte::is_text_like_file(write("e.monkeybyteext", bin)),
          "unknown extension with binary content is not text-like");

    // Negative launch path: nonexistent file must fail cleanly, not throw.
    std::string err;
    check(!monkeybyte::launch_external((dir / "missing.mp4").string(), err),
          "launch_external on missing file fails");
    check(!err.empty(), "launch_external reports an error");

    fs::remove_all(dir);
}

// ── FileService (§10) ───────────────────────────────────────────────
void test_file_service() {
    std::cout << "FileService\n";
    const auto dir = make_temp_dir("files");
    monkeybyte::FileService svc(dir);

    check(svc.write("hello.txt", "world").has_value(), "write file");
    auto content = svc.read("hello.txt");
    check(content && *content == "world", "read back content");

    check(svc.mkdir("sub/deep").has_value(), "mkdir nested");
    check(svc.write("sub/deep/x.cpp", "int main(){}").has_value(), "write nested");

    auto root = svc.list("");
    check(root && root->size() == 2, "list root has 2 entries");
    check(root && root->front().is_dir, "dirs sorted first (§4.2)");

    // sandbox: escape attempts rejected
    check(!svc.read("../outside.txt").has_value(), "reject ../ escape");
    check(!svc.write("/etc/monkeybyte_evil", "x").has_value(), "reject absolute escape");
    check(svc.resolve("sub/../hello.txt").has_value(), "resolve normalizes inside");

    check(svc.remove("hello.txt").has_value(), "delete file");
    check(!svc.read("hello.txt").has_value(), "deleted file unreadable");

    // rename (tree context menu)
    check(svc.write("old.txt", "data").has_value(), "write for rename");
    check(svc.rename("old.txt", "new.txt").has_value(), "rename file");
    check(!svc.read("old.txt").has_value(), "old name gone after rename");
    check(svc.read("new.txt") && *svc.read("new.txt") == "data",
          "new name has content");
    check(!svc.rename("new.txt", "../escape.txt").has_value(),
          "reject rename escape");
    check(!svc.rename("/etc/passwd", "x.txt").has_value(),
          "reject rename from outside workspace");

    // hidden filtering (Explorer "Show Hidden Files" setting)
    check(svc.write(".hidden_file", "x").has_value(), "write dotfile");
    {
        auto l = svc.list("");
        bool found = false;
        if (l)
            for (const auto& e : *l)
                if (e.name == ".hidden_file") found = true;
        check(!found, "dotfiles hidden by default");
    }
    svc.set_show_hidden(true);
    {
        auto l = svc.list("");
        bool found = false;
        if (l)
            for (const auto& e : *l)
                if (e.name == ".hidden_file") found = true;
        check(found, "dotfiles listed when show_hidden enabled");
    }

    fs::remove_all(dir);
}


// ── ChimpFlow settings + HTTP contract (§CHIMPFLOW) ─────────────────
void test_chimpflow_settings_and_client() {
    std::cout << "ChimpFlow settings/client\n";
    using monkeybyte::ChimpFlowClient;
    using monkeybyte::ChimpFlowError;
    using monkeybyte::ChimpFlowSettings;
    using monkeybyte::HttpResponse;

    const auto dir = make_temp_dir("chimpflow_settings");
    monkeybyte::SettingsStore store((dir / "settings.db").string());
    const auto defaults = store.load_chimpflow();
    check(!defaults.enabled && defaults.read_assistant && defaults.dictation_enabled &&
              defaults.server_url == "http://127.0.0.1" && defaults.port == 8090 &&
              defaults.api_key.empty() && defaults.tts_model == "pocket-tts" &&
              defaults.stt_model == "whisper" && defaults.voice.empty(),
          "ChimpFlow safe defaults");

    ChimpFlowSettings settings;
    settings.enabled = true;
    settings.read_assistant = false;
    settings.dictation_enabled = false;
    settings.server_url = "http://localhost/";
    settings.port = 18090;
    settings.api_key = "test-key";
    settings.tts_model = "pocket-tts-test";
    settings.stt_model = "whisper-test";
    settings.voice = "alba";
    store.save_chimpflow(settings);
    const auto loaded = store.load_chimpflow();
    check(loaded.enabled && !loaded.read_assistant && !loaded.dictation_enabled &&
              loaded.server_url == "http://localhost/" && loaded.port == 18090 &&
              loaded.api_key == "test-key" && loaded.tts_model == "pocket-tts-test" &&
              loaded.stt_model == "whisper-test" && loaded.voice == "alba",
          "ChimpFlow every field round-trips");
    store.set("chimpflow.port", "not-a-number");
    check(store.load_chimpflow().port == 8090, "ChimpFlow corrupt port uses default");
    store.save_chimpflow(settings);

    check(monkeybyte::chimpflow_base_url(settings) == "http://localhost:18090",
          "ChimpFlow URL strips trailing slash and appends port");
    settings.server_url = "http://[::1]";
    check(monkeybyte::chimpflow_base_url(settings) == "http://[::1]:18090",
          "ChimpFlow IPv6 loopback URL");
    const std::vector<std::string> rejected = {
        "https://127.0.0.1", "http://example.com", "http://127.0.0.1:8090",
        "http://127.0.0.1/v1", "http://user@127.0.0.1", "http://0.0.0.0"};
    for (const auto& url : rejected) {
        settings.server_url = url;
        bool threw = false;
        try {
            (void)monkeybyte::chimpflow_base_url(settings);
        } catch (const ChimpFlowError&) {
            threw = true;
        }
        check(threw, "ChimpFlow rejects non-loopback/ambiguous URL: " + url);
    }
    settings.server_url = "http://127.0.0.1";
    settings.port = 0;
    bool bad_port = false;
    try {
        (void)monkeybyte::chimpflow_base_url(settings);
    } catch (const ChimpFlowError&) {
        bad_port = true;
    }
    check(bad_port, "ChimpFlow rejects port zero");
    fs::remove_all(dir);
}

monkeybyte::HttpResponse test_http_response(long status, const std::string& body) {
    monkeybyte::HttpResponse response;
    response.status = status;
    response.body.assign(body.begin(), body.end());
    return response;
}

void test_chimpflow_http_contract() {
    std::cout << "ChimpFlow HTTP contract\n";
    using monkeybyte::ChimpFlowClient;
    using monkeybyte::ChimpFlowError;
    using monkeybyte::ChimpFlowSettings;
    using monkeybyte::HttpRequest;
    using monkeybyte::HttpResponse;

    ChimpFlowSettings settings;
    settings.api_key = "test-key";
    settings.voice = "alba";
    std::vector<HttpRequest> requests;
    ChimpFlowClient client([&](const HttpRequest& request, std::stop_token) {
        requests.push_back(request);
        if (request.url.ends_with("/healthz"))
            return test_http_response(200, R"({"status":"ok","service":"chimpflow"})");
        if (request.url.ends_with("/v1/models"))
            return test_http_response(200, R"({"data":[{"id":"pocket-tts"}]})");
        if (request.url.ends_with("/v1/voices?model=pocket-tts"))
            return test_http_response(200, R"({"data":[{"id":"alba"},{"id":"anna"}]})");
        if (request.url.ends_with("/v1/voices?model=kokoro%20%2B%20chatterbox"))
            return test_http_response(200, R"({"data":[{"id":"af_heart"}]})");
        if (request.url.ends_with("/v1/audio/speech"))
            return test_http_response(200, std::string("A\0B\x01", 4));
        if (request.url.ends_with("/v1/audio/transcriptions"))
            return test_http_response(200, R"({"text":"  hello agent \n"})");
        return test_http_response(404, R"({"error":"unexpected route"})");
    });

    client.health(settings);
    check(client.list_models(settings) == std::vector<std::string>{"pocket-tts"},
          "model discovery parses runtime ids");
    check(client.list_voices(settings) == (std::vector<std::string>{"alba", "anna"}),
          "voice discovery parses runtime ids");
    const auto speech = client.synthesize(settings, "Hello from MonkeyByte", "alba");
    check(speech == (std::vector<std::uint8_t>{'A', 0, 'B', 1}),
          "TTS response remains binary-safe");
    const std::vector<float> stt_samples = {0.0f, 0.5f, -0.5f};
    const auto wav = monkeybyte::make_wav_16k_mono(stt_samples);
    check(client.transcribe(settings, wav) == "hello agent",
          "STT response text is trimmed");
    check(requests.size() == 5, "all five API calls used the transport");
    check(requests[0].headers.empty(), "health does not require auth");
    for (std::size_t i = 1; i < requests.size(); ++i) {
        const auto& headers = requests[i].headers;
        check(headers.size() == 1 && headers[0].first == "Authorization" &&
                  headers[0].second == "Bearer test-key",
              "authenticated endpoint uses bearer key " + std::to_string(i));
    }
    check(requests[1].url == "http://127.0.0.1:8090/v1/models" &&
              requests[2].url ==
                  "http://127.0.0.1:8090/v1/voices?model=pocket-tts",
          "discovery URLs include the selected TTS model");
    const auto tts = nlohmann::json::parse(requests[3].body);
    check(tts.at("model") == "pocket-tts" && tts.at("voice") == "alba" &&
              tts.at("input") == "Hello from MonkeyByte" &&
              tts.at("response_format") == "wav" && requests[3].method == "POST",
          "TTS request matches OpenAI-compatible contract");
    const auto& multipart = requests[4].body;
    const std::string wav_bytes(reinterpret_cast<const char*>(wav.data()), wav.size());
    check(multipart.find(wav_bytes) != std::string::npos &&
              multipart.find("name=\"model\"\r\n\r\nwhisper\r\n") != std::string::npos &&
              requests[4].content_type.find("boundary=") != std::string::npos,
          "STT multipart preserves WAV bytes and includes model");
    settings.tts_model = "kokoro + chatterbox";
    check(client.list_voices(settings) == std::vector<std::string>{"af_heart"} &&
              requests.back().url.ends_with(
                  "/v1/voices?model=kokoro%20%2B%20chatterbox"),
          "voice discovery percent-encodes the model query");

    for (const long status : {401L, 403L, 502L, 503L}) {
        ChimpFlowClient failing([&](const HttpRequest&, std::stop_token) {
            return test_http_response(status, R"({"error":"specific gateway error"})");
        });
        bool caught = false;
        try {
            (void)failing.list_voices(settings);
        } catch (const ChimpFlowError& e) {
            caught = e.status() == status &&
                     std::string(e.what()).find("specific gateway error") != std::string::npos;
        }
        check(caught, "gateway error surfaces status/detail " + std::to_string(status));
    }
    ChimpFlowClient malformed([](const HttpRequest&, std::stop_token) {
        return test_http_response(200, "not-json");
    });
    bool bad_json = false;
    try {
        (void)malformed.list_models(settings);
    } catch (const ChimpFlowError& e) {
        bad_json = std::string(e.what()).find("invalid JSON") != std::string::npos;
    }
    check(bad_json, "malformed discovery JSON is an explicit error");

    bool saw_cancellation = false;
    ChimpFlowClient cancelled([&](const HttpRequest&, std::stop_token token) {
        saw_cancellation = token.stop_requested();
        return test_http_response(200, R"({"data":[]})");
    });
    std::stop_source stop;
    stop.request_stop();
    check(cancelled.list_models(settings, stop.get_token()).empty() && saw_cancellation,
          "stop token reaches the transport");

    settings.api_key.clear();
    const char* old_env = std::getenv("CHIMPFLOW_KEY");
    const std::string saved_env = old_env ? old_env : "";
    ::setenv("CHIMPFLOW_KEY", "environment-key", 1);
    check(monkeybyte::resolved_chimpflow_api_key(settings) == "environment-key",
          "empty stored key falls back to CHIMPFLOW_KEY");
    settings.api_key = "explicit-key";
    check(monkeybyte::resolved_chimpflow_api_key(settings) == "explicit-key",
          "explicit stored key wins over environment");
    if (old_env) ::setenv("CHIMPFLOW_KEY", saved_env.c_str(), 1);
    else ::unsetenv("CHIMPFLOW_KEY");
}

void test_wav_contract() {
    std::cout << "ChimpFlow WAV/multipart\n";
    const std::vector<float> samples = {0.0f, 0.5f, -0.5f, 1.0f, -1.0f};
    const auto wav = monkeybyte::make_wav_16k_mono(samples);
    monkeybyte::WavAudio parsed;
    std::string error;
    check(monkeybyte::parse_wav(wav, parsed, error) && parsed.sample_rate == 16000 &&
              parsed.samples.size() == samples.size() &&
              std::abs(parsed.samples[1] - 0.5f) < 0.0001f &&
              std::abs(parsed.samples[2] + 0.5f) < 0.0001f,
          "16-bit capture WAV round-trip");
    check(wav.size() == 44 + samples.size() * 2, "WAV header/data sizes are exact");

    const auto with_bits = [&](int bits) {
        auto out = wav;
        const auto set16 = [&out](std::size_t p, unsigned value) {
            out[p] = static_cast<std::uint8_t>(value & 0xff);
            out[p + 1] = static_cast<std::uint8_t>(value >> 8);
        };
        const auto set32 = [&out](std::size_t p, std::uint32_t value) {
            for (std::size_t i = 0; i < 4; ++i)
                out[p + i] = static_cast<std::uint8_t>(value >> (i * 8));
        };
        const std::size_t sample_bytes = static_cast<std::size_t>(bits / 8);
        const std::size_t data_bytes = samples.size() * sample_bytes;
        // RIFF chunks are padded to an even byte count (24-bit * five samples
        // is odd); the production parser deliberately rejects a missing pad.
        out.resize(44 + data_bytes + (data_bytes & 1u));
        set32(4, static_cast<std::uint32_t>(out.size() - 8));
        set32(28, 16000u * static_cast<std::uint32_t>(sample_bytes));
        set16(32, static_cast<unsigned>(sample_bytes));
        set16(34, static_cast<unsigned>(bits));
        set32(40, static_cast<std::uint32_t>(samples.size() * sample_bytes));
        for (std::size_t i = 0; i < samples.size(); ++i) {
            const std::size_t p = 44 + i * sample_bytes;
            if (bits == 24) {
                const std::int32_t value = static_cast<std::int32_t>(samples[i] * 8388607.0f);
                const auto raw = static_cast<std::uint32_t>(value);
                out[p] = static_cast<std::uint8_t>(raw);
                out[p + 1] = static_cast<std::uint8_t>(raw >> 8);
                out[p + 2] = static_cast<std::uint8_t>(raw >> 16);
            } else {
                const auto raw = static_cast<std::uint32_t>(
                    static_cast<std::int32_t>(samples[i] * 2147483647.0f));
                for (std::size_t b = 0; b < 4; ++b)
                    out[p + b] = static_cast<std::uint8_t>(raw >> (b * 8));
            }
        }
        return out;
    };
    for (const int bits : {24, 32}) {
        const auto encoded = with_bits(bits);
        check(monkeybyte::parse_wav(encoded, parsed, error) &&
                  parsed.samples.size() == samples.size() &&
                  std::abs(parsed.samples[1] - 0.5f) < 0.0001f &&
                  std::abs(parsed.samples[2] + 0.5f) < 0.0001f,
              std::to_string(bits) + "-bit PCM WAV playback parse");
    }

    auto truncated = wav;
    truncated.pop_back();
    check(!monkeybyte::parse_wav(truncated, parsed, error) && !error.empty(),
          "truncated WAV is rejected");
    auto stereo = wav;
    stereo[22] = 2;
    check(!monkeybyte::parse_wav(stereo, parsed, error), "stereo WAV is rejected");
    auto bad_rate = wav;
    bad_rate[24] = bad_rate[25] = bad_rate[26] = bad_rate[27] = 0;
    check(!monkeybyte::parse_wav(bad_rate, parsed, error), "zero sample rate is rejected");

    const auto multipart = monkeybyte::make_stt_multipart("test-boundary", "whisper", wav);
    const std::string wav_bytes(reinterpret_cast<const char*>(wav.data()), wav.size());
    check(multipart.find(wav_bytes) != std::string::npos &&
              multipart.find("filename=\"dictation.wav\"") != std::string::npos &&
              multipart.find("name=\"model\"\r\n\r\nwhisper\r\n") != std::string::npos &&
              multipart.ends_with("--test-boundary--\r\n"),
          "multipart body is binary-safe and complete");
    bool bad_model = false;
    try {
        (void)monkeybyte::make_stt_multipart("test", "bad\r\nmodel", wav);
    } catch (const std::invalid_argument&) {
        bad_model = true;
    }
    check(bad_model, "multipart rejects header injection in model name");
}


// ── ChimpFlow orchestration (§CHIMPFLOW) ────────────────────────────
void test_speech_stream() {
    std::cout << "Speech stream segmentation\n";
    monkeybyte::SpeechStreamSegmenter stream;
    check(stream.append("First sen").empty(),
          "partial sentence stays buffered across deltas");
    auto chunks = stream.append("tence. Second sen");
    check(chunks.size() == 1 && chunks[0] == "First sentence.",
          "first complete sentence streams before the bubble closes");
    chunks = stream.append("tence! Final");
    check(chunks.size() == 1 && chunks[0] == " Second sentence!",
          "second sentence is emitted once in FIFO order");
    check(stream.take_remainder() == " Final" && stream.take_remainder().empty(),
          "bubble close takes only the unspoken remainder");

    chunks = stream.append("**Bold sentence.** Next");
    check(chunks.size() == 1 && chunks[0] == "**Bold sentence.**",
          "Markdown closing markers stay with the streamed sentence");
    check(stream.take_remainder() == " Next", "Markdown tail remains ordered");

    chunks = stream.append("Value 3.14 is fine. Next");
    check(chunks.size() == 1 && chunks[0] == "Value 3.14 is fine.",
          "decimal point is not a sentence boundary");
    check(stream.take_remainder() == " Next", "decimal tail remains for final flush");

    // Every partition of the tag, including one character per delta.
    const std::string tag = "0.16.1.";
    for (unsigned mask = 0; mask < (1u << (tag.size() - 1)); ++mask) {
        stream.append("Git tag ");
        std::size_t start = 0;
        for (std::size_t i = 0; i < tag.size(); ++i) {
            if (i + 1 < tag.size() && !(mask & (1u << i))) continue;
            check(stream.append(tag.substr(start, i + 1 - start)).empty(),
                  "a dot after a digit at the end of a delta needs lookahead");
            start = i + 1;
        }
        check(stream.append(" Next.") == std::vector<std::string>{"Git tag 0.16.1.", " Next."} &&
                  stream.take_remainder().empty(), "stream partition preserves version and next sentence");
    }
    check(stream.append("Value 3.").empty() && stream.append("14.").empty() &&
              stream.take_remainder() == "Value 3.14." && stream.take_remainder().empty(),
          "final numeric sentence flushes exactly once at bubble close");
    stream.append("Tag 0.");
    stream.clear();
    check(stream.append("New reply.") == std::vector<std::string>{"New reply."},
          "interrupt drops a pending numeric fragment");

    chunks = stream.append("Café 🐒 works! Next");
    check(chunks.size() == 1 && chunks[0] == "Café 🐒 works!",
          "UTF-8 text is split only at a valid sentence boundary");
    check(stream.take_remainder() == " Next", "UTF-8 tail remains intact");

    chunks = stream.append("Wait… Next");
    check(chunks.size() == 1 && chunks[0] == "Wait…",
          "complete UTF-8 ellipsis is a streaming boundary");
    check(stream.take_remainder() == " Next", "ellipsis tail remains intact");

    check(stream.append("Still streaming").empty(), "incomplete prose is held");
    chunks = stream.append(".");
    check(chunks == std::vector<std::string>{"Still streaming."} &&
              stream.take_remainder().empty(),
          "a period-only delta queues the sentence without waiting for a tool or finish");
    chunks = stream.append("One. Two? **Three!** “Four.”");
    check(chunks == std::vector<std::string>{"One.", " Two?", " **Three!**", " “Four.”"} &&
              stream.take_remainder().empty(),
          "all sentences including the final quoted sentence stream immediately");
    check(stream.append("!").empty() && stream.append("[Preview](image.png)").empty() &&
              stream.take_remainder() == "![Preview](image.png)",
          "an image marker split across deltas stays intact");
    chunks = stream.append("Before.\n```cpp\nx.y();");
    check(chunks == std::vector<std::string>{"Before."} && stream.append(" // Wait.").empty(),
          "punctuation inside a streaming code fence stays buffered");
    chunks = stream.append("\n```\nAfter.");
    check(chunks.size() == 1 && chunks.front().contains("x.y();") &&
              chunks.front().ends_with("After.") && stream.take_remainder().empty(),
          "prose following a closed fence is spoken without another event");

    chunks = stream.append("First paragraph.\n\nSecond");
    check(chunks.size() == 1 && chunks[0] == "First paragraph.",
          "paragraph separators do not create whitespace-only TTS chunks");
    check(stream.take_remainder() == "Second", "paragraph tail remains ordered");

    stream.append("Discard this partial sentence");
    stream.clear();
    check(stream.take_remainder().empty(), "clear drops stale stream state");
}

void test_audio_playback_volume() {
    std::cout << "Audio playback volume\n";
    const auto near = [](float actual, float expected) {
        return std::abs(actual - expected) < 0.0005f;
    };

    const std::vector<float> raw{0.01f, -0.01f, 0.05f, -0.05f,
                                 0.5f, -0.5f, 0.98f, -0.98f};
    auto samples = raw;
    monkeybyte::apply_playback_volume(samples, 1.0F);
    // cppcheck-suppress knownConditionTrueFalse // std::span mutation is opaque to cppcheck
    check(samples == raw, "100 percent volume preserves every ChimpFlow sample exactly");

    monkeybyte::apply_playback_volume(samples, 0.5F);
    check(std::equal(samples.begin(), samples.end(), raw.begin(),
                     [&](float actual, float source) {
                         return near(actual, source * 0.5F);
                     }),
          "50 percent volume applies -6.02 dB of amplitude gain");

    samples = raw;
    monkeybyte::apply_playback_volume(samples, 0.25F);
    check(std::equal(samples.begin(), samples.end(), raw.begin(),
                     [&](float actual, float source) {
                         return near(actual, source * 0.25F);
                     }),
          "25 percent volume applies -12.04 dB of amplitude gain");

    monkeybyte::apply_playback_volume(samples, 0.0F);
    check(std::all_of(samples.begin(), samples.end(),
                      [](float sample) { return sample == 0.0F; }),
          "zero percent volume is digital silence");

    samples = raw;
    monkeybyte::apply_playback_volume(samples, -1.0F);
    check(std::all_of(samples.begin(), samples.end(),
                      [](float sample) { return sample == 0.0F; }),
          "negative gain clamps to silence");
    samples = raw;
    monkeybyte::apply_playback_volume(samples, 2.0F);
    // cppcheck-suppress knownConditionTrueFalse // std::span mutation is opaque to cppcheck
    check(samples == raw, "excessive gain clamps to unchanged unity playback");
}

class FakeAudioBackend final : public monkeybyte::AudioBackend {
public:
    void start_recording() override {
        ++record_starts;
        recording = true;
    }
    std::vector<float> stop_recording() override {
        ++record_stops;
        recording = false;
        return recorded_samples;
    }
    void play(std::uint32_t rate, std::vector<float> samples,
              std::function<void()> on_drained) override {
        ++play_calls;
        last_rate = rate;
        last_samples = std::move(samples);
        drained = std::move(on_drained);
    }
    void stop_playback() override {
        ++playback_stops;
        drained = {};
    }
    void set_volume(float value) override { volume = value; }
    void complete() {
        auto callback = std::move(drained);
        drained = {};
        if (callback) callback();
    }

    int record_starts = 0;
    int record_stops = 0;
    int play_calls = 0;
    int playback_stops = 0;
    bool recording = false;
    float volume = 1.0F;
    std::uint32_t last_rate = 0;
    std::vector<float> last_samples;
    std::vector<float> recorded_samples;
    std::function<void()> drained;
};

bool pump_voice_until(const std::function<bool()>& predicate, int attempts = 3000) {
    auto context = Glib::MainContext::get_default();
    for (int i = 0; i < attempts; ++i) {
        if (predicate()) return true;
        while (context->iteration(false)) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

void test_chimpflow_voice_service() {
    std::cout << "ChimpFlow VoiceService\n";
    using monkeybyte::ChimpFlowClient;
    using monkeybyte::ChimpFlowSettings;
    using monkeybyte::DictationState;
    using monkeybyte::VoiceCatalog;
    using monkeybyte::VoiceService;

    const std::string plain = monkeybyte::speech_text(
        "# Hello\n\n**world** [link](https://example.invalid) "
        "![image](image.png)\n\n```cpp\nanswer();\n```\n\nMonkey 🐒");
    check(plain.find("Hello") != std::string::npos &&
              plain.find("world") != std::string::npos &&
              plain.find("link") != std::string::npos &&
              plain.find("answer();") != std::string::npos &&
              plain.find("Monkey 🐒") != std::string::npos &&
              plain.find("https://") == std::string::npos &&
              plain.find("```") == std::string::npos,
          "speech_text preserves prose/UTF-8 and drops Markdown wiring");

    struct FakeState {
        std::mutex mutex;
        std::vector<std::string> spoken;
        int transcription_calls = 0;
        bool fail_next_speech = false;
    };
    auto state = std::make_shared<FakeState>();
    auto client = std::make_shared<ChimpFlowClient>(
        [state](const monkeybyte::HttpRequest& request, std::stop_token) {
            std::lock_guard lock(state->mutex);
            if (request.url.ends_with("/healthz"))
                return test_http_response(200, R"({"status":"ok"})");
            if (request.url.ends_with("/v1/models"))
                return test_http_response(200, R"({"data":[{"id":"pocket-tts"},{"id":"kokoro-82m"},{"id":"chatterbox"}]})");
            if (request.url.ends_with("/v1/voices?model=pocket-tts"))
                return test_http_response(200, R"({"data":[{"id":"alba"},{"id":"anna"}]})");
            if (request.url.ends_with("/v1/voices?model=kokoro-82m"))
                return test_http_response(200, R"({"data":[{"id":"af_heart"},{"id":"af_bella"}]})");
            if (request.url.ends_with("/v1/voices?model=chatterbox"))
                return test_http_response(200, R"({"data":[{"id":"default"}]})");
            if (request.url.ends_with("/v1/audio/speech")) {
                const auto json = nlohmann::json::parse(request.body);
                state->spoken.push_back(json.at("input").get<std::string>());
                if (state->fail_next_speech) {
                    state->fail_next_speech = false;
                    return test_http_response(502, R"({"error":"engine test failure"})");
                }
                const auto wav = monkeybyte::make_wav_16k_mono(
                    std::vector<float>{0.1f, 0.2f});
                return test_http_response(
                    200, std::string(reinterpret_cast<const char*>(wav.data()),
                                     wav.size()));
            }
            if (request.url.ends_with("/v1/audio/transcriptions")) {
                ++state->transcription_calls;
                return test_http_response(200, R"({"text":"  dictated text  "})");
            }
            return test_http_response(404, R"({"error":"unexpected route"})");
        });

    const auto dir = make_temp_dir("voice_service");
    monkeybyte::SettingsStore store((dir / "settings.db").string());
    ChimpFlowSettings config;
    config.enabled = true;
    config.api_key = "test-key";
    config.voice = "alba";
    store.save_chimpflow(config);
    auto audio = std::make_shared<FakeAudioBackend>();
    VoiceService service(store, client, audio);

    service.set_playback_volume(0.65F);
    check(audio->volume == 0.65F && service.playback_volume() == 0.65F,
          "speech volume reaches the audio backend");
    service.toggle_playback_mute();
    check(audio->volume == 0.0F && service.playback_volume() == 0.0F,
          "mute sets playback volume to zero");
    service.toggle_playback_mute();
    check(audio->volume == 0.65F && service.playback_volume() == 0.65F,
          "unmute restores the last audible volume");
    service.set_playback_volume(-1.0F);
    check(service.playback_volume() == 0.0F, "volume clamps negative input");
    service.set_playback_volume(2.0F);
    check(service.playback_volume() == 1.0F, "volume clamps excessive input");
    service.set_playback_volume(0.65F);

    VoiceCatalog catalog;
    std::string discovery_error = "pending";
    service.discover(config, [&](const VoiceCatalog& result, const std::string& error) {
        catalog = result;
        discovery_error = error;
    });
    check(pump_voice_until([&] { return discovery_error != "pending"; }) &&
              discovery_error.empty() &&
              catalog.models == (std::vector<std::string>{
                                    "pocket-tts", "kokoro-82m", "chatterbox"}) &&
              catalog.selected_model == "pocket-tts" &&
              catalog.voices == (std::vector<std::string>{"alba", "anna"}),
          "discovery returns models and selected-model voices on the main context");
    config.tts_model = "kokoro-82m";
    discovery_error = "pending";
    service.discover(config, [&](const VoiceCatalog& result, const std::string& error) {
        catalog = result;
        discovery_error = error;
    });
    check(pump_voice_until([&] { return discovery_error != "pending"; }) &&
              discovery_error.empty() && catalog.selected_model == "kokoro-82m" &&
              catalog.voices == (std::vector<std::string>{"af_heart", "af_bella"}),
          "changing model discovers that model's voices");
    config.tts_model = "removed-model";
    discovery_error = "pending";
    service.discover(config, [&](const VoiceCatalog& result, const std::string& error) {
        catalog = result;
        discovery_error = error;
    });
    check(pump_voice_until([&] { return discovery_error != "pending"; }) &&
              discovery_error.empty() && catalog.selected_model == "pocket-tts" &&
              catalog.voices == (std::vector<std::string>{"alba", "anna"}),
          "stale saved model falls back to an available model and its voices");

    std::string transcript;
    std::string last_error;
    service.signal_dictation_text().connect(
        [&](const std::string& text) { transcript = text; });
    service.signal_error().connect(
        [&](const std::string& error) { last_error = error; });

    monkeybyte::SpeechStreamSegmenter stream;
    for (const auto& delta : {"**Git tag** 0.", "16", ".", "1.", " Second message."})
        for (const auto& chunk : stream.append(delta))
            service.speak(chunk);
    check(service.speech_active() && service.queued_speech() == 1,
          "last sentence already queued while the stream is still open");
    check(pump_voice_until([&] { return audio->play_calls == 1; }),
          "first assistant utterance reaches playback");
    check(audio->play_calls == 1 && audio->last_rate == 16000 &&
              audio->last_samples.size() == 2,
          "second utterance waits for first drained callback");
    audio->complete();
    check(pump_voice_until([&] { return audio->play_calls == 2; }),
          "drained playback advances FIFO speech queue");
    service.speak(stream.take_remainder());
    check(service.queued_speech() == 0, "late tool or turn end never repeats the last sentence");
    audio->complete();
    check(pump_voice_until([&] { return !service.speech_active(); }),
          "speech queue drains to idle");
    {
        std::lock_guard lock(state->mutex);
        check(state->spoken.size() == 2 && state->spoken[0] == "Git tag 0.16.1." &&
                  state->spoken[1] == "Second message.",
              "assistant speech is Markdown-clean and FIFO");
    }

    state->fail_next_speech = true;
    service.speak("Failing utterance");
    service.speak("Recovery utterance");
    check(pump_voice_until([&] { return audio->play_calls == 3; }),
          "one failed TTS item does not block later speech");
    check(last_error.find("engine test failure") != std::string::npos,
          "assistant synthesis failure is visible");
    audio->complete();
    check(pump_voice_until([&] { return !service.speech_active(); }),
          "recovery utterance completes");

    bool preview_done = false;
    std::string preview_error = "pending";
    service.preview(config, "alba", [&](const std::string& error) {
        preview_error = error;
        preview_done = true;
    });
    check(pump_voice_until([&] { return audio->play_calls == 4; }),
          "voice preview reaches playback");
    audio->complete();
    check(pump_voice_until([&] { return preview_done; }) && preview_error.empty(),
          "voice preview reports drained completion");

    audio->recorded_samples.assign(5000, 0.1f);
    service.toggle_dictation();
    check(service.dictation_state() == DictationState::Recording && audio->recording,
          "first mic toggle starts recording");
    service.speak("Queued while recording");
    check(audio->play_calls == 4, "recording suppresses speaker feedback");
    service.toggle_dictation();
    check(service.dictation_state() == DictationState::Transcribing && !audio->recording,
          "second mic toggle stops recording and starts STT");
    check(pump_voice_until([&] {
              return service.dictation_state() == DictationState::Idle &&
                     transcript == "dictated text";
          }),
          "dictation returns trimmed review text without auto-send");
    check(pump_voice_until([&] { return audio->play_calls == 5; }),
          "speech queued during dictation resumes afterward");
    audio->complete();

    service.speak("Cancel active speech");
    check(pump_voice_until([&] { return audio->play_calls == 6; }),
          "speech active before stop_all");
    service.stop_all();
    check(!service.speech_active() && service.queued_speech() == 0,
          "stop_all cancels active and queued speech");
    audio->complete(); // stale/no callback after intentional cancellation
    check(!service.speech_active(), "stale drained callback cannot resurrect speech");

    config.enabled = false;
    store.save_chimpflow(config);
    service.reload();
    const auto spoken_before = [&] {
        std::lock_guard lock(state->mutex);
        return state->spoken.size();
    }();
    service.speak("Must stay silent");
    check(state->spoken.size() == spoken_before && !service.speech_active(),
          "master disable stops assistant narration");
    service.toggle_dictation();
    check(last_error.find("Enable ChimpFlow") != std::string::npos &&
              service.dictation_state() == DictationState::Idle,
          "disabled dictation fails with actionable feedback");

    config.enabled = true;
    store.save_chimpflow(config);
    service.reload();
    audio->recorded_samples = {0.0f};
    transcript = "unchanged";
    service.toggle_dictation();
    service.toggle_dictation();
    check(service.dictation_state() == DictationState::Idle && transcript.empty(),
          "short recording returns empty transcript without STT");

    bool cancelled_preview = false;
    std::string cancelled_error;
    service.preview(config, "alba", [&](const std::string& error) {
        cancelled_preview = true;
        cancelled_error = error;
    });
    check(pump_voice_until([&] { return audio->play_calls == 7; }),
          "second preview active before cancellation");
    service.stop_all();
    check(cancelled_preview && cancelled_error.find("cancelled") != std::string::npos,
          "cancelling preview completes its callback and clears UI busy state");

    const int before_timeout = audio->play_calls;
    service.speak("Missing drain.");
    service.speak("Next sentence.");
    check(pump_voice_until([&] { return audio->play_calls == before_timeout + 1; }),
          "first sentence starts playback");
    auto stale_drain = audio->drained;
    check(pump_voice_until([&] { return audio->play_calls == before_timeout + 2; }, 8000)
              && last_error.find("timed out") != std::string::npos,
          "missing drain reports an error and advances narration");
    if (stale_drain) stale_drain();
    while (Glib::MainContext::get_default()->iteration(false)) {}
    check(service.speech_active(), "late drain cannot finish the following sentence");
    service.stop_all();

    for (const std::string action : {"record", "stop", "workspace"}) {
        const int started = audio->play_calls;
        service.speak("Currently speaking.");
        service.speak("Queued sentence.");
        check(pump_voice_until([&] { return audio->play_calls == started + 1; }) &&
              service.queued_speech() == 1, action + " test starts with active and queued audio");
        auto late_drain = audio->drained;
        if (action == "record") service.toggle_dictation();
        else if (action == "stop") service.stop_speech();
        else service.stop_all();
        check(!service.speech_active() && !service.queued_speech() && !audio->drained,
              action + " interrupts playback and removes queued speech");
        if (action == "record") {
            check(audio->recording, "microphone recording continues after speech interruption");
            service.toggle_dictation();
        }
        if (late_drain) late_drain();
        while (Glib::MainContext::get_default()->iteration(false)) {}
        check(!service.speech_active() && audio->play_calls == started + 1,
              action + " ignores a late drain notification");
    }

    config.stt_model.clear();
    store.save_chimpflow(config);
    service.reload();
    const int record_starts_before = audio->record_starts;
    service.toggle_dictation();
    check(service.dictation_state() == DictationState::Idle &&
              // Virtual call through VoiceService is opaque to cppcheck.
              audio->record_starts == record_starts_before && // cppcheck-suppress knownConditionTrueFalse
              last_error.find("STT model") != std::string::npos,
          "dictation rejects missing required configuration before opening mic");
    service.stop_all();
    fs::remove_all(dir);
}

// ── SettingsStore (§10.2) ───────────────────────────────────────────
void test_settings_store() {
    std::cout << "SettingsStore\n";
    const auto dir = make_temp_dir("settings");
    monkeybyte::SettingsStore store((dir / "test.db").string());

    store.set("workspace", "/tmp/ws");
    check(store.get("workspace").value_or("") == "/tmp/ws", "kv round-trip");
    check(!store.get("missing").has_value(), "missing key empty");

    monkeybyte::InterfaceSettings iface;
    iface.font_size = 16;
    iface.tab_size = 4;
    iface.word_wrap = false;
    iface.theme = "light";
    iface.browser_home_url = "http://localhost:3000";
    store.save_interface(iface);
    const auto loaded = store.load_interface();
    check(loaded.font_size == 16 && loaded.tab_size == 4 && !loaded.word_wrap &&
              loaded.theme == "light" &&
              loaded.browser_home_url == "http://localhost:3000",
          "interface round-trip");

    iface.show_hidden = true;
    iface.show_line_numbers = false;
    iface.highlight_current_line = false;
    store.save_interface(iface);
    const auto loaded2 = store.load_interface();
    check(loaded2.show_hidden && !loaded2.show_line_numbers &&
              !loaded2.highlight_current_line,
          "interface new fields round-trip");

    // chat appearance overrides (§4.5 Chat group)
    check(loaded2.chat_font_size == 0 && loaded2.chat_bg.empty() &&
              loaded2.chat_user_bg.empty() && loaded2.chat_user_text.empty() &&
              loaded2.chat_assistant_bg.empty() &&
              loaded2.chat_assistant_text.empty(),
          "chat appearance defaults to theme (0 / empty)");
    iface.chat_font_size = 15;
    iface.chat_bg = "#101010";
    iface.chat_user_bg = "#ff0000";
    iface.chat_user_text = "#00ff00";
    iface.chat_assistant_bg = "#0000ff";
    iface.chat_assistant_text = "#ffffff";
    store.save_interface(iface);
    const auto loaded3 = store.load_interface();
    check(loaded3.chat_font_size == 15 && loaded3.chat_bg == "#101010" &&
              loaded3.chat_user_bg == "#ff0000" &&
              loaded3.chat_user_text == "#00ff00" &&
              loaded3.chat_assistant_bg == "#0000ff" &&
              loaded3.chat_assistant_text == "#ffffff",
          "chat appearance round-trip");

    // search excludes: seeded with defaults on first load, then round-trip
    const auto seeded = store.load_search_excludes();
    check(seeded == monkeybyte::SettingsStore::default_search_excludes(),
          "search excludes seeded with defaults");
    check(store.get("search.excludes").has_value(),
          "search excludes persisted in saved settings");
    store.save_search_excludes({"vendor", "*.gen"});
    const auto custom = store.load_search_excludes();
    check(custom.size() == 2 && custom[0] == "vendor" && custom[1] == "*.gen",
          "search excludes round-trip");

    // model_prompts binding (§4.5), keyed by the daedalus model name
    check(store.get_model_system_prompt("some-model") == 0,
          "unbound model prompt is 0");
    monkeybyte::SystemPrompt p;
    p.name = "Reviewer";
    p.prompt = "Review the code.";
    p.is_default = true;
    store.save_system_prompt(p);
    auto prompts = store.list_system_prompts();
    check(prompts.size() == 1 && prompts[0].is_default && prompts[0].id > 0,
          "system prompt insert + id");

    store.set_model_system_prompt("some-model", prompts[0].id);
    check(store.get_model_system_prompt("some-model") == prompts[0].id,
          "model system-prompt binding");
    store.set_model_system_prompt("some-model", 0);
    check(store.get_model_system_prompt("some-model") == 0,
          "model system-prompt unbind");

    // agent host-policy disabled lists (§4.5 Agent tab)
    check(store.load_disabled_skills().empty(), "disabled skills empty");
    store.save_disabled_skills({"firefox", "memory-leak"});
    check(store.load_disabled_skills().size() == 2 &&
              store.load_disabled_skills()[0] == "firefox",
          "disabled skills round-trip");
    store.save_disabled_skills({});
    check(store.load_disabled_skills().empty(), "disabled skills cleared");
    store.save_disabled_tools({"execute_bash"});
    check(store.load_disabled_tools().size() == 1 &&
              store.load_disabled_tools()[0] == "execute_bash",
          "disabled tools round-trip");

    store.delete_system_prompt(prompts[0].id);
    check(store.list_system_prompts().empty(), "prompt delete");

    fs::remove_all(dir);
}

// ── McpBridge (daedalus registry) ────────────────────────────────────
void test_mcp_bridge() {
    std::cout << "McpBridge\n";
    const fs::path dir = fs::temp_directory_path() / "monkeybyte_test_mcp_bridge";
    fs::remove_all(dir);
    fs::create_directories(dir);

    auto store = workbench::SettingsStore::for_home(dir);

    monkeybyte::McpServer srv;
    srv.name = "filesystem";
    srv.command = "npx -y @modelcontextprotocol/server-filesystem /tmp";
    srv.env_json = "{\"MY_KEY\":\"v\"}";
    monkeybyte::mcp_bridge::save(store, srv);

    auto servers = monkeybyte::mcp_bridge::list(store);
    check(servers.size() == 1 && servers[0].enabled, "bridge round-trip");
    check(servers[0].command == srv.command, "bridge command join");

    // argv split reaches the daedalus model
    auto raw = store.get_mcp_server("filesystem");
    check(raw && raw->command == "npx" && raw->args.size() == 3 &&
              raw->env.at("MY_KEY") == "v",
          "bridge argv + env conversion");

    // edit preserves fields the UI doesn't model (description/transport)
    if (raw) {
        auto d = *raw;
        d.description = "keep me";
        store.upsert_mcp_server(d);
    }
    srv.command = "npx -y @other/server";
    monkeybyte::mcp_bridge::save(store, srv);
    raw = store.get_mcp_server("filesystem");
    check(raw && raw->description == "keep me" && raw->command == "npx" &&
              raw->args.size() == 2,
          "bridge edit preserves unmodeled fields");

    monkeybyte::mcp_bridge::remove(store, "filesystem");
    check(monkeybyte::mcp_bridge::list(store).empty(), "bridge remove");

    // per-server enable/disable toggle (Settings → MCP Servers switch)
    monkeybyte::mcp_bridge::save(store, srv);
    auto toggled = monkeybyte::mcp_bridge::list(store);
    check(toggled.size() == 1 && toggled[0].enabled, "server re-added enabled");
    toggled[0].enabled = false;
    monkeybyte::mcp_bridge::save(store, toggled[0]);
    toggled = monkeybyte::mcp_bridge::list(store);
    check(toggled.size() == 1 && !toggled[0].enabled, "disable round-trip");
    monkeybyte::mcp_bridge::remove(store, "filesystem");

    fs::remove_all(dir);
}

// ── McpBridge::parse_json (raw provider JSON import, §5.4) ───────────
void test_mcp_json_import() {
    std::cout << "McpBridge::parse_json\n";

    // Claude/VS Code "mcpServers" wrapper with two stdio servers
    {
        const std::string text = R"({
            "mcpServers": {
                "filesystem": {
                    "command": "npx",
                    "args": ["-y", "@modelcontextprotocol/server-filesystem", "/tmp"],
                    "env": { "MY_KEY": "v" }
                },
                "github": { "command": "docker", "args": ["run", "gh-mcp"] }
            }
        })";
        auto parsed = monkeybyte::mcp_bridge::parse_json(text);
        check(parsed.has_value(), "json: mcpServers wrapper parses");
        check(parsed && parsed->size() == 2, "json: wrapper yields 2 servers");
        if (parsed && parsed->size() == 2) {
            const auto& fs_srv = (*parsed)[0];
            check(fs_srv.name == "filesystem" && fs_srv.transport == "stdio" &&
                      fs_srv.command == "npx" && fs_srv.args.size() == 3 &&
                      fs_srv.args[0] == "-y" &&
                      fs_srv.env.at("MY_KEY") == "v" && fs_srv.enabled,
                  "json: stdio fields");
            check((*parsed)[1].name == "github" &&
                      (*parsed)[1].args.size() == 2,
                  "json: second server");
        }
    }

    // Single keyed object: { "name": { ...config... } }
    {
        auto parsed = monkeybyte::mcp_bridge::parse_json(
            R"({ "sqlite": { "command": "uvx", "args": ["mcp-server-sqlite"] } })");
        check(parsed && parsed->size() == 1 &&
                  (*parsed)[0].name == "sqlite" &&
                  (*parsed)[0].command == "uvx",
              "json: single keyed object");
    }

    // Bare single-server config with explicit "name"
    {
        auto parsed = monkeybyte::mcp_bridge::parse_json(
            R"({ "name": "bare", "command": "node", "args": ["srv.js"],
                 "enabled": false })");
        check(parsed && parsed->size() == 1 &&
                  (*parsed)[0].name == "bare" &&
                  !(*parsed)[0].enabled,
              "json: bare config with name");
    }

    // HTTP endpoint: url + Authorization header → streamable-http + bearer
    {
        auto parsed = monkeybyte::mcp_bridge::parse_json(R"({
            "mcpServers": {
                "remote": {
                    "url": "https://example.com/mcp",
                    "headers": { "Authorization": "Bearer tok123" }
                }
            }
        })");
        check(parsed && parsed->size() == 1 &&
                  (*parsed)[0].transport == "streamable-http" &&
                  (*parsed)[0].url == "https://example.com/mcp" &&
                  (*parsed)[0].bearer_token == "tok123",
              "json: http url + bearer token");
    }

    // Error cases
    check(!monkeybyte::mcp_bridge::parse_json("{ not json").has_value(),
          "json: invalid JSON rejected");
    check(!monkeybyte::mcp_bridge::parse_json(R"({ "mcpServers": {} })")
              .has_value(),
          "json: empty mcpServers rejected");
    check(!monkeybyte::mcp_bridge::parse_json(
              R"({ "command": "npx" })")
              .has_value(),
          "json: bare config without name rejected");
    check(!monkeybyte::mcp_bridge::parse_json(
              R"({ "mcpServers": { "broken": {} } })")
              .has_value(),
          "json: server without command/url rejected");
}

// ── ModelBridge (daedalus provider/model registry, §4.5/§10.2) ───────
void test_model_bridge() {
    std::cout << "ModelBridge\n";
    const fs::path dir = fs::temp_directory_path() / "monkeybyte_test_model_bridge";
    fs::remove_all(dir);
    fs::create_directories(dir);

    auto registry = workbench::SettingsStore::for_home(dir);
    monkeybyte::SettingsStore prompts((dir / "mb.db").string());

    // provider CRUD
    monkeybyte::UiProvider p;
    p.name = "TestProv";
    p.host = "https://api.test";
    p.api_key = "${TEST_KEY}";
    monkeybyte::model_bridge::save_provider(registry, p);
    auto providers = monkeybyte::model_bridge::list_providers(registry);
    check(providers.size() == 1 && providers[0].host == "https://api.test" &&
              providers[0].chat_endpoint == "/v1/chat/completions",
          "provider round-trip");

    // §ProviderPlugins — plugin column round-trips; unset stays empty
    // (daedalus auto-detects from name/host).
    check(providers[0].plugin.empty(), "plugin defaults to auto-detect");
    p.plugin = "lmstudio";
    monkeybyte::model_bridge::save_provider(registry, p);
    providers = monkeybyte::model_bridge::list_providers(registry);
    check(providers.size() == 1 && providers[0].plugin == "lmstudio",
          "plugin round-trip");

    // model referencing the provider by name
    monkeybyte::UiModel m;
    m.name = "test-1";
    m.provider = "TestProv";
    m.model_id = "Test-Model-1";
    m.max_context_size = 8192;
    m.temperature = 0.3;
    m.is_default = true;
    monkeybyte::model_bridge::save_model(registry, m);
    auto models = monkeybyte::model_bridge::list_models(registry, prompts);
    check(models.size() == 1 && models[0].is_default &&
              models[0].max_context_size == 8192,
          "model round-trip + default flag");
    check(monkeybyte::model_bridge::display_name(models[0]) ==
              "TestProv - Test-Model-1",
          "display name format (§7.1)");

    // resolve_model merges provider host/key (what ChatController uses)
    const auto resolved = registry.resolve_model("test-1");
    check(resolved && resolved->host == "https://api.test" &&
              resolved->api_key == "${TEST_KEY}" &&
              resolved->model_id == "Test-Model-1",
          "resolve_model merges provider");
    check(resolved && resolved->plugin == "lmstudio",
          "resolve_model carries provider plugin");

    // ${ENV_VAR} placeholder resolution (§4.5 env-key badge)
    setenv("MB_TEST_KEY", "secret", 1);
    check(monkeybyte::model_bridge::resolve_env_key("${MB_TEST_KEY}") == "secret",
          "env key resolved");
    check(monkeybyte::model_bridge::resolve_env_key("plain-key") == "plain-key",
          "plain key passthrough");
    check(monkeybyte::model_bridge::resolve_env_key("${MB_TEST_KEY_UNSET}").empty(),
          "unset env resolves empty");

    // default-model switching (Settings → Models dropdown)
    monkeybyte::UiModel m2 = m;
    m2.name = "test-2";
    m2.model_id = "Test-Model-2";
    m2.is_default = false;
    monkeybyte::model_bridge::save_model(registry, m2);
    monkeybyte::model_bridge::set_default_model(registry, "test-2");
    models = monkeybyte::model_bridge::list_models(registry, prompts);
    bool first_default = true, second_default = false;
    for (const auto& mm : models) {
        if (mm.name == "test-1") first_default = mm.is_default;
        if (mm.name == "test-2") second_default = mm.is_default;
    }
    check(models.size() == 2 && !first_default && second_default,
          "set_default_model switches");

    // Independent read_image role: shared provider/model pair, visible badge,
    // no change to the text default, and an explicit legacy reset.
    monkeybyte::model_bridge::set_read_image_model(registry, "TestProv", "test-1");
    models = monkeybyte::model_bridge::list_models(registry, prompts);
    bool first_image = false, second_image = true, text_still_second = false;
    for (const auto& mm : models) {
        if (mm.name == "test-1") first_image = mm.is_read_image;
        if (mm.name == "test-2") {
            second_image = mm.is_read_image;
            text_still_second = mm.is_default;
        }
    }
    check(first_image && !second_image && text_still_second,
          "read_image role is independent from text default");
    monkeybyte::model_bridge::set_read_image_model(registry, "", "");
    models = monkeybyte::model_bridge::list_models(registry, prompts);
    check(std::none_of(models.begin(), models.end(), [](const auto& mm) {
              return mm.is_read_image;
          }),
          "clear read_image role restores same-as-text default");
    monkeybyte::model_bridge::set_read_image_model(registry, "TestProv", "test-1");

    // system-prompt binding via the bridge (monkeybyte.db model_prompts)
    monkeybyte::SystemPrompt sp;
    sp.name = "Reviewer";
    sp.prompt = "Review.";
    prompts.save_system_prompt(sp);
    const long pid = prompts.list_system_prompts()[0].id;
    monkeybyte::model_bridge::set_model_system_prompt(prompts, "test-1", pid);
    models = monkeybyte::model_bridge::list_models(registry, prompts);
    long bound = -1;
    for (const auto& mm : models)
        if (mm.name == "test-1") bound = mm.system_prompt_id;
    check(bound == pid, "model system-prompt binding");

    // provider delete cascades to its models and their prompt bindings
    monkeybyte::model_bridge::remove_provider(registry, prompts, "TestProv");
    check(monkeybyte::model_bridge::list_models(registry, prompts).empty(),
          "provider delete cascades to models");
    check(prompts.get_model_system_prompt("test-1") == 0,
          "provider delete clears prompt bindings");
    check(registry.get_read_image_model_selection().empty(),
          "provider delete clears read_image role");

    fs::remove_all(dir);
}

// ── ModelBridge legacy migration (monkeybyte.db `models` → daedalus) ─
void test_model_bridge_migration() {
    std::cout << "ModelBridge migration\n";
    const fs::path dir = make_temp_dir("model_bridge_legacy");
    const auto db_path = (dir / "legacy.db").string();

    // Seed a pre-split `models` table (full provider config inline).
    {
        sqlite3* raw = nullptr;
        check(sqlite3_open(db_path.c_str(), &raw) == SQLITE_OK, "legacy db open");
        const char* ddl = R"sql(
CREATE TABLE models(
    provider_name TEXT PRIMARY KEY,
    base_url TEXT NOT NULL,
    endpoint TEXT NOT NULL,
    model_name TEXT NOT NULL,
    api_key TEXT NOT NULL DEFAULT '',
    max_context INTEGER NOT NULL DEFAULT 4096,
    temperature REAL NOT NULL DEFAULT 0.7,
    is_default INTEGER NOT NULL DEFAULT 0,
    system_prompt_id INTEGER NOT NULL DEFAULT 0
);
INSERT INTO models VALUES('OldProv','https://api.old','/v1/chat/completions',
    'old-model','old-key',4096,0.7,1,7);
)sql";
        check(sqlite3_exec(raw, ddl, nullptr, nullptr, nullptr) == SQLITE_OK,
              "legacy models seeded");
        sqlite3_close(raw);
    }

    const fs::path dhome = dir / "daedalus";
    fs::create_directories(dhome);
    auto registry = workbench::SettingsStore::for_home(dhome);
    {
        monkeybyte::SettingsStore legacy(db_path);
        monkeybyte::model_bridge::migrate_legacy_models(legacy, registry);
    }

    monkeybyte::SettingsStore prompts((dir / "mb.db").string());
    const auto models = monkeybyte::model_bridge::list_models(registry, prompts);
    check(models.size() == 1 && models[0].is_default, "migration moves model");
    check(monkeybyte::model_bridge::display_name(models[0]) ==
              "OldProv - old-model",
          "migration keeps display name");
    const auto resolved = registry.resolve_model("OldProv");
    check(resolved && resolved->host == "https://api.old" &&
              resolved->api_key == "old-key",
          "migration moves provider config");
    {
        monkeybyte::SettingsStore legacy(db_path);
        check(legacy.get_model_system_prompt("OldProv") == 7,
              "migration moves prompt binding");
        check(legacy.read_legacy_models().empty(), "legacy table dropped");
        // idempotent: second run changes nothing
        monkeybyte::model_bridge::migrate_legacy_models(legacy, registry);
    }
    check(monkeybyte::model_bridge::list_models(registry, prompts).size() == 1,
          "migration idempotent");

    fs::remove_all(dir);
}

// ── ModelBridge thinking levels (daedalus §ThinkingLevel) ────────────
void test_model_bridge_thinking_levels() {
    std::cout << "ModelBridge thinking levels\n";
    using monkeybyte::UiModel;
    using monkeybyte::UiProvider;
    namespace mb = monkeybyte::model_bridge;
    using workbench::ThinkingLevel;
    const fs::path dir = fs::temp_directory_path() / "monkeybyte_test_mb_thinking";
    fs::remove_all(dir);
    fs::create_directories(dir);

    auto registry = workbench::SettingsStore::for_home(dir);
    monkeybyte::SettingsStore prompts((dir / "mb.db").string());

    auto add = [&](const std::string& pname, const std::string& host,
                   const std::string& plugin, const std::string& model_id) {
        UiProvider p;
        p.name = pname;
        p.host = host;
        p.api_key = "k";
        p.plugin = plugin;
        mb::save_provider(registry, p);
        UiModel m;
        m.name = pname;
        m.provider = pname;
        m.model_id = model_id;
        mb::save_model(registry, m);
    };
    add("mm", "https://api.minimax.io", "", "MiniMax-M3");   // host auto-detect
    add("kimi", "https://api.moonshot.ai", "", "kimi-k3");   // host auto-detect
    add("kimi31", "https://api.moonshot.ai", "", "kimi-k3.1-pro");
    add("kimi31hs", "https://api.moonshot.ai", "", "kimi-k3.1-pro-highspeed");
    add("code31", "https://api.kimi.com/coding/v1", "", "k3.1-pro");
    add("code31hs", "https://api.kimi.ai/coding/v1", "", "k3.1-pro-highspeed");
    add("plain", "https://api.example.com", "", "gpt-x");    // openai-compatible
    // Exact pre-Strata saved-row shape: the generic plugin was pinned before
    // the Strata plugin existed, and the local host has no "strata" substring.
    add("strata", "http://ubuntu-pc:8083", "openai-compatible",
        "qwen3.8-flash-next-iq3_xxs");

    auto visible = mb::list_models(registry,prompts);
    check(visible.size()==2 && registry.list_models().size()==8,
          "Hosted providers are hidden from Icarus without deleting stored models");
    auto catalog = nlohmann::json::array({{{"id","strata"},{"levels",{"None","Low","High"}}}});
    check(mb::catalog_levels(catalog,"strata") == std::vector<ThinkingLevel>(
        {ThinkingLevel::None,ThinkingLevel::Low,ThinkingLevel::High}), "CLI thinking levels preserved");
    check(mb::catalog_levels(catalog,"other").empty(),"unknown model has no levels");
    catalog[0]["levels"]={"High"};
    check(mb::catalog_levels(catalog,"strata")==std::vector{ThinkingLevel::High},
          "capability changes come from the CLI");
    add("hint", "https://api.example.com", "minimax", "MiniMax-M3");
    check(mb::list_models(registry,prompts).size()==2,"exclude hosted plugin by explicit hint");

    fs::remove_all(dir);
}

// ── WorkspaceTree logic (§4.2) ──────────────────────────────────────
void test_workspace_tree_logic() {
    std::cout << "WorkspaceTree (logic)\n";
    std::unordered_set<std::string> expanded = {"/ws/src", "/ws/docs"};
    check(monkeybyte::WorkspaceTree::is_expanded(expanded, "/ws/src"),
          "expanded path found");
    check(!monkeybyte::WorkspaceTree::is_expanded(expanded, "/ws/other"),
          "unexpanded path not found");
}

// ── SearchService (§4.3) ────────────────────────────────────────────
void test_search_service() {
    std::cout << "SearchService\n";
    const auto dir = make_temp_dir("search");
    {
        std::ofstream(dir / "a.txt") << "hello world\nsecond line\n";
        std::ofstream(dir / "b.txt") << "nothing here\n";
        std::ofstream(dir / "utf8.txt") << "hello wörld\n"; // UTF-8 stays text
        fs::create_directories(dir / ".hidden");
        std::ofstream(dir / ".hidden" / "c.txt") << "hello hidden\n";
        // fake binary: contains the needle plus a NUL (like a.out would)
        const char bin[] = {'H', 'E', 'L', 'L', 'O', '\0', '\x01', '\x02'};
        std::ofstream(dir / "bin.dat", std::ios::binary).write(bin, sizeof(bin));
        // excludable entries: build dir + object file
        fs::create_directories(dir / "build");
        std::ofstream(dir / "build" / "x.txt") << "hello from build\n";
        std::ofstream(dir / "obj.o") << "hello object\n";
    }
    // no excludes: everything text matches, incl. build/ and obj.o
    const auto hits = monkeybyte::SearchService::search(dir, "HELLO");
    check(hits.size() == 4, "no excludes: text + UTF-8 + build + obj.o");
    check(std::none_of(hits.begin(), hits.end(),
                       [](const auto& h) {
                           return h.path.find("bin.dat") != std::string::npos;
                       }),
          "binary file with needle not matched");

    // default excludes: build dir and *.o skipped
    const auto excl = monkeybyte::SearchService::search(
        dir, "HELLO", monkeybyte::SettingsStore::default_search_excludes());
    check(excl.size() == 2, "default excludes skip build dir and *.o");
    check(std::any_of(excl.begin(), excl.end(),
                      [](const auto& h) {
                          return h.path.find("a.txt") != std::string::npos;
                      }),
          "correct file matched");
    check(std::any_of(excl.begin(), excl.end(),
                      [](const auto& h) {
                          return h.path.find("utf8.txt") != std::string::npos;
                      }),
          "UTF-8 file matched");
    // relative-path pattern form
    check(monkeybyte::SearchService::search(dir, "HELLO", {"build/*"}).size() == 3,
          "relative-path exclude skips build subtree");
    check(monkeybyte::SearchService::search(dir, "").empty(), "empty query empty");
    fs::remove_all(dir);
}

// ── Markdown (§7.4) ─────────────────────────────────────────────────
void test_markdown() {
    std::cout << "Markdown\n";
    using monkeybyte::Markdown;

    check(Markdown::to_pango("a & b <c>").find("&amp;") != std::string::npos,
          "escapes ampersand");
    check(Markdown::to_pango("a & b").find("&") != std::string::npos,
          "plain text passes");
    check(Markdown::to_pango("**bold**").find("<b>bold</b>") != std::string::npos,
          "bold");
    check(Markdown::to_pango("*it*").find("<i>it</i>") != std::string::npos,
          "italic");
    check(Markdown::to_pango("**not italic**").find("<i>") == std::string::npos,
          "bold not confused with italic");
    check(Markdown::to_pango("use `x.y()`").find("monospace") != std::string::npos,
          "inline code");
    const auto fenced = Markdown::to_pango("```cpp\nint x = 1;\n```");
    check(fenced.find("monospace") != std::string::npos, "fenced code block");
    check(fenced.find("#cba6f7") != std::string::npos, "keyword highlighted");
    const auto snippets = Markdown::blocks(
        "Before\n\n```cpp example\nif (a < b) {\n    run();\n}\n```\nAfter\n\n~~~\nx & y\n~~~");
    check(snippets.size() == 4 && snippets[1].code && snippets[1].code->language == "cpp" &&
          snippets[1].code->source == "if (a < b) {\n    run();\n}" &&
          snippets[1].markup.contains("&lt;") && !snippets[1].markup.contains("background=") &&
          snippets[3].code && snippets[3].code->language.empty() &&
          snippets[3].code->source == "x & y", "code panels preserve raw copy text and language");
    const auto partial = Markdown::blocks("```python\nprint(1)");
    check(partial.size() == 1 && partial.front().code && partial.front().code->source == "print(1)",
          "unfinished code fence preserves the last line");
    check(Markdown::to_pango("- one\n- two").find("• one") != std::string::npos,
          "list bullet");
    const auto rich = Markdown::to_pango(
        "# Heading\n\n3. **Bold _and italic_**\n4. ~~Removed~~\n\n"
        "- [x] Done\n- [ ] Later\n  - Detail\n\n> Quoted\n\n---");
    check(rich.contains("155%") && rich.contains("3. <b>Bold <i>and italic</i></b>") &&
          rich.contains("4. <s>Removed</s>") && rich.contains("☑ Done") &&
          rich.contains("☐ Later") && rich.contains("◦ Detail") && rich.contains("▎ Quoted"),
          "headings, numbered lists, nested emphasis, task lists, quotes and strike");
    const auto table = Markdown::blocks(
        "Intro\n\n| Left | Center | Right |\n|:---|:---:|---:|\n"
        "| a\\|b | **two** | `3` |\n\nAfter");
    check(table.size() == 3 && table[1].rows.size() == 2 && table[1].rows[1].size() == 3 &&
          table[1].rows[1][0].markup == "a|b" && table[1].rows[1][1].markup == "<b>two</b>" &&
          table[1].rows[1][1].alignment == .5f && table[1].rows[1][2].alignment == 1.f &&
          table[1].rows[1][2].markup.contains("monospace") && table[2].markup == "After",
          "tables retain escaped pipes, inline formatting, column alignment and surrounding text");
    const auto links = Markdown::to_pango(
        "<span foreground='red'>raw</span> [web](https://example.org/?a=1&b=2) [bad](javascript:alert)");
    check(links.contains("&lt;span") && links.contains("href=\"https://example.org/?a=1&amp;b=2") &&
          !links.contains("href=\"javascript:"), "escape agent markup and restrict active link schemes");
    check(Markdown::blocks("~~~text\nA | B\n---|---\n1 | 2\n~~~").front().rows.empty(),
          "table examples inside fences stay code");
    // Streaming deltas can end mid-fence, before the language line's
    // newline arrives — must not throw (std::out_of_range → GLib abort).
    bool threw = false;
    try {
        Markdown::to_pango("```");
        Markdown::to_pango("```cpp");
        Markdown::to_pango("some text\n```python");
        Markdown::to_pango("```cpp\nint x = 1;\n```\nmore\n```");
    } catch (const std::exception&) {
        threw = true;
    }
    check(!threw, "partial trailing fence does not throw");
}

// ── MarkdownToHtml (§6 preview tabs) ────────────────────────────────
void test_markdown_to_html() {
    std::cout << "MarkdownToHtml\n";
    using monkeybyte::MarkdownToHtml;

    check(MarkdownToHtml::to_body("# Title").find("<h1>Title</h1>") != std::string::npos,
          "heading becomes h1");
    check(MarkdownToHtml::to_body("**bold**").find("<strong>bold</strong>") != std::string::npos,
          "bold becomes strong");
    check(MarkdownToHtml::to_body("```cpp\nint x = 1;\n```").find("<pre>") != std::string::npos,
          "fenced code block becomes pre");
    check(MarkdownToHtml::to_body("- one\n- two").find("<li>one</li>") != std::string::npos,
          "list becomes ul/li");
    check(MarkdownToHtml::to_body("| a |\n| - |\n| b |").find("<table>") != std::string::npos,
          "table becomes table");
    check(MarkdownToHtml::to_body("<script>alert(1)</script>").find("<script>") == std::string::npos,
          "raw HTML is dropped (safe mode)");
    const auto dark = MarkdownToHtml::to_document("# T", /*dark=*/true);
    check(dark.find("<!DOCTYPE html>") != std::string::npos &&
              dark.find("<h1>") != std::string::npos,
          "document wraps body in full html");
    check(dark.find("#1e1e2e") != std::string::npos, "dark palette (Mocha)");
    check(MarkdownToHtml::to_document("# T", /*dark=*/false).find("#eff1f5") != std::string::npos,
          "light palette (Latte)");
}

// ── SkillDiscovery (§4.5 Agent tab) ──────────────────────────────────
void test_skill_discovery() {
    std::cout << "SkillDiscovery\n";
    const auto dir = make_temp_dir("skills");

    fs::create_directories(dir / "firefox");
    {
        std::ofstream f(dir / "firefox" / "SKILL.md");
        f << "---\nname: firefox\ndescription: \"Drive the browser\"\n---\n\nBody.\n";
    }
    fs::create_directories(dir / "minimal");
    {
        std::ofstream f(dir / "minimal" / "SKILL.md");
        f << "---\nname: minimal\n---\n";
    }
    fs::create_directories(dir / "not-a-skill"); // no SKILL.md — skipped

    const auto skills = monkeybyte::discover_skills(dir);
    check(skills.size() == 2, "two skills discovered, non-skill dir skipped");
    const auto find = [&](const std::string& n) -> const monkeybyte::SkillEntry* {
        const auto it = std::find_if(
            skills.begin(), skills.end(),
            [&](const monkeybyte::SkillEntry& s) { return s.name == n; });
        return it != skills.end() ? &*it : nullptr;
    };
    const auto* ff = find("firefox");
    check(ff && ff->description == "Drive the browser",
          "front-matter name + quoted description parsed");
    const auto* min = find("minimal");
    check(min && min->description.empty(), "missing description tolerated");

    fs::create_directories(dir / "fallback");
    {
        std::ofstream f(dir / "fallback" / "SKILL.md");
        f << "no front matter here\n";
    }
    const auto skills2 = monkeybyte::discover_skills(dir);
    const bool fell_back = std::any_of(
        skills2.begin(), skills2.end(),
        [](const monkeybyte::SkillEntry& s) { return s.name == "fallback"; });
    check(fell_back, "no front matter falls back to directory name");

    check(monkeybyte::discover_skills(dir / "does-not-exist").empty(),
          "missing root yields empty list");

    fs::remove_all(dir);
}

// ── File icons (§4.2 symbolic set) ──────────────────────────────────
void test_file_icons() {
    std::cout << "FileIcons\n";
    using monkeybyte::file_icon_name;

    check(file_icon_name("src", true) == "mb-folder-symbolic", "folder closed");
    // cppcheck-suppress knownConditionTrueFalse // const-evaluated by cppcheck; regression value is intentional
    check(file_icon_name("src", true, true) == "mb-folder-open-symbolic",
          "folder expanded");
    check(file_icon_name("main.cpp", false) == "mb-file-code-symbolic",
          "code by extension");
    check(file_icon_name("MAIN.CPP", false) == "mb-file-code-symbolic",
          "extension match is case-insensitive");
    check(file_icon_name("run.sh", false) == "mb-file-script-symbolic", "script");
    check(file_icon_name("logo.png", false) == "mb-file-image-symbolic", "image");
    check(file_icon_name("deps.tar.gz", false) == "mb-file-archive-symbolic",
          "archive by last extension");
    check(file_icon_name("CMakeLists.txt", false) == "mb-file-config-symbolic",
          "exact filename beats extension");
    check(file_icon_name("README.md", false) == "mb-file-doc-symbolic", "readme");
    check(file_icon_name("package.json", false) == "mb-file-data-symbolic",
          "package manifest");
    check(file_icon_name(".env", false) == "mb-file-lock-symbolic", "dotfile env");
    check(file_icon_name("mystery.xyz", false) == "mb-file-symbolic",
          "unknown falls back to generic file");
    check(file_icon_name("noext", false) == "mb-file-symbolic",
          "extensionless falls back to generic file");
}

} // namespace

// ── HtmlToText (§6 web_fetch) ───────────────────────────────────────
void test_html_to_text() {
    std::cout << "HtmlToText\n";
    using monkeybyte::HtmlToText;

    check(HtmlToText::to_text("<p>Hello <b>world</b></p>") == "Hello world",
          "inline tags stripped");
    check(HtmlToText::to_text("<p>one</p><p>two</p>") == "one\ntwo",
          "block tags produce line breaks");
    check(HtmlToText::to_text(
              "<div><script>var x = 1;</script><style>.a{}</style>keep</div>") ==
              "keep",
          "script/style content dropped");
    check(HtmlToText::to_text("fish &amp; chips &lt;ok&gt; &quot;q&quot; &#39;"
                              " &nbsp;x") == "fish & chips <ok> \"q\" ' x",
          "entities decoded");
    check(HtmlToText::to_text("<p>a</p>\n\n\n\n<p>b</p>") == "a\n\nb",
          "blank-line runs collapse to one");
    check(HtmlToText::to_text("plain text") == "plain text",
          "plain text passes through");
    check(HtmlToText::to_text("<!-- hidden -->visible") == "visible",
          "comments dropped");
}



// ── FileTemplates (§4.2 "Add File from Template…") ──────────────────
void test_file_templates() {
    std::cout << "FileTemplates\n";
    using monkeybyte::include_guard_name;
    using monkeybyte::file_templates;

    check(include_guard_name("foo-bar.h") == "FOO_BAR_H", "guard: dash and dot fold");
    check(include_guard_name("My File.hpp") == "MY_FILE_HPP", "guard: uppercase + space");
    check(include_guard_name("") == "", "guard: empty");

    const auto& tmpls = file_templates();
    check(!tmpls.empty(), "templates registered");
    bool all_labeled = true, all_nonempty = true;
    for (const auto& t : tmpls) {
        if (t.label.empty() || t.default_name.empty()) all_labeled = false;
        if (t.make_content(t.default_name).empty()) all_nonempty = false;
    }
    check(all_labeled, "all templates have label + default name");
    check(all_nonempty, "all templates produce content");

    const auto header = tmpls.front().make_content("thing.h");
    check(header.find("#ifndef THING_H") != std::string::npos &&
              header.find("#endif // THING_H") != std::string::npos,
          "header template guard matches filename");
}


void test_project_types() {
    std::cout << "ProjectTypes\n";
    using monkeybyte::ProjectTypeLibrary;

    // temp dir fixture
    const std::string base = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp")
        + "/mb_ptypes_test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base + "/types/film.templates");
    std::filesystem::create_directories(base + "/ws_cpp");
    std::filesystem::create_directories(base + "/ws_film");
    std::filesystem::create_directories(base + "/ws_blank");

    auto write = [](const std::string& p, const std::string& text) {
        std::ofstream f(p, std::ios::trunc);
        f << text;
    };

    write(base + "/types/generic.md",
          "---\nid: generic\nname: Generic\n---\n\nGeneric prompt body.\n");
    write(base + "/types/cpp.md",
          "---\nid: cpp\nname: C++\ndescription: C++ project\n"
          "detect: CMakeLists.txt, *.cpp\n---\n\nC++ prompt body.\n");
    write(base + "/types/film.md",
          "---\nid: film\nname: Filmmaking\ndetect: *.fountain\n---\n\nFilm prompt.\n");
    write(base + "/types/bare.md", "No front matter here, just a prompt.\n");
    write(base + "/types/film.templates/script.fountain", "Title: T\n");

    ProjectTypeLibrary lib(base + "/types");

    // parse + scan
    check(lib.list().size() == 4, "scan: 4 types loaded (sorted)");
    check(lib.list().front().id == "bare", "scan: sorted by id");
    const auto* cpp = lib.find("cpp");
    check(cpp != nullptr, "find: cpp present");
    check(cpp && cpp->name == "C++" && cpp->description == "C++ project",
          "parse: name + description");
    check(cpp && cpp->detect_patterns.size() == 2 &&
              cpp->detect_patterns[0] == "CMakeLists.txt" &&
              cpp->detect_patterns[1] == "*.cpp",
          "parse: detect patterns split on comma");
    check(cpp && cpp->system_prompt == "C++ prompt body.", "parse: body is trimmed prompt");
    const auto* film = lib.find("film");
    check(film && !film->templates_dir.empty() &&
              film->templates_dir.find("film.templates") != std::string::npos,
          "parse: templates dir derived from id");
    const auto* bare = lib.find("bare");
    check(bare && bare->system_prompt.find("No front matter") == 0,
          "parse: no front matter -> whole file is prompt, id from filename");

    // pattern matching
    check(ProjectTypeLibrary::pattern_matches("*.fountain", "scene1.fountain"),
          "pattern: suffix glob matches");
    check(!ProjectTypeLibrary::pattern_matches("*.fountain", "scene1.md"),
          "pattern: suffix glob rejects other ext");
    check(ProjectTypeLibrary::pattern_matches("CMakeLists.txt", "CMakeLists.txt"),
          "pattern: exact filename");
    check(!ProjectTypeLibrary::pattern_matches("CMakeLists.txt", "cmakelists.txt"),
          "pattern: exact is case-sensitive");

    // heuristics
    write(base + "/ws_cpp/CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\n");
    write(base + "/ws_film/scene1.fountain", "INT. X - DAY\n");
    check(lib.detect(base + "/ws_cpp") == cpp, "detect: CMakeLists.txt -> cpp");
    check(lib.detect(base + "/ws_film") == film, "detect: *.fountain -> film");
    check(lib.detect(base + "/ws_blank") == lib.find("generic"),
          "detect: empty dir -> generic");

    // stamp read/write
    check(!ProjectTypeLibrary::read_stamp(base + "/ws_blank").has_value(),
          "stamp: none in workspace without AGENTS.md");
    std::string err;
    check(ProjectTypeLibrary::write_stamp(base + "/ws_blank", "film", &err),
          "stamp: write creates AGENTS.md (" + err + ")");
    const auto s1 = ProjectTypeLibrary::read_stamp(base + "/ws_blank");
    check(s1 && *s1 == "film", "stamp: read back film");
    check(lib.detect(base + "/ws_blank") == film, "detect: stamp beats heuristics");
    // replace stamp on existing file
    check(ProjectTypeLibrary::write_stamp(base + "/ws_blank", "cpp", &err),
          "stamp: rewrite ok");
    const auto s2 = ProjectTypeLibrary::read_stamp(base + "/ws_blank");
    check(s2 && *s2 == "cpp", "stamp: replaced with cpp");
    // existing AGENTS.md without stamp gets one prepended
    write(base + "/ws_cpp/AGENTS.md", "# My Project\n\nNotes.\n");
    check(ProjectTypeLibrary::write_stamp(base + "/ws_cpp", "cpp", &err), "stamp: prepend ok");
    std::ifstream in(base + "/ws_cpp/AGENTS.md");
    std::string first;
    std::getline(in, first);
    check(first == "<!-- monkeybyte:type: cpp -->", "stamp: first line of existing file");
    const auto s3 = ProjectTypeLibrary::read_stamp(base + "/ws_cpp");
    check(s3 && *s3 == "cpp", "stamp: read from prepended file");

    // update_prompt: body replaced, front matter preserved
    const auto* film2 = lib.find("film");
    check(film2 != nullptr, "update_prompt: film present");
    check(ProjectTypeLibrary::update_prompt(*film2, "New film prompt.", nullptr),
          "update_prompt: write ok");
    const auto reparsed = ProjectTypeLibrary::parse_file(base + "/types/film.md");
    check(reparsed.system_prompt == "New film prompt.",
          "update_prompt: body replaced");
    check(reparsed.name == "Filmmaking" && reparsed.detect_patterns.size() == 1,
          "update_prompt: front matter preserved");
    // no-front-matter file: whole file becomes the new prompt
    check(ProjectTypeLibrary::update_prompt(*lib.find("bare"), "Bare v2.", nullptr),
          "update_prompt: bare file write ok");
    check(ProjectTypeLibrary::parse_file(base + "/types/bare.md").system_prompt == "Bare v2.",
          "update_prompt: bare file body replaced");

    // scaffold_workspace: dir + stamped AGENTS.md + templates copied
    const std::string ws_new = base + "/new_film_ws";
    check(ProjectTypeLibrary::scaffold_workspace(ws_new, film2, nullptr),
          "scaffold: creates film workspace");
    check(std::filesystem::exists(ws_new + "/AGENTS.md"), "scaffold: AGENTS.md written");
    check(std::filesystem::exists(ws_new + "/script.fountain"),
          "scaffold: template copied");
    const auto s4 = ProjectTypeLibrary::read_stamp(ws_new);
    check(s4 && *s4 == "film", "scaffold: stamp readable");
    // idempotent: rerun keeps existing files (AGENTS.md modified by user)
    { std::ofstream f(ws_new + "/script.fountain"); f << "USER EDITS\n"; }
    check(ProjectTypeLibrary::scaffold_workspace(ws_new, film2, nullptr),
          "scaffold: rerun ok");
    std::ifstream chk(ws_new + "/script.fountain");
    std::string first_line;
    std::getline(chk, first_line);
    check(first_line == "USER EDITS", "scaffold: never overwrites existing files");
    // nullptr type = plain folder, no stamp
    const std::string ws_plain = base + "/plain";
    check(ProjectTypeLibrary::scaffold_workspace(ws_plain, nullptr, nullptr),
          "scaffold: plain folder ok");
    check(!std::filesystem::exists(ws_plain + "/AGENTS.md"),
          "scaffold: plain folder gets no AGENTS.md");

    std::filesystem::remove_all(base);
}

void test_fountain_zoom() {
    std::cout << "test_fountain_zoom\n";
    using monkeybyte::HtmlView;
    const double eps = 1e-9;
    // Standard 1080p desktop at 100%: no zoom needed.
    check(std::abs(HtmlView::fountain_default_zoom(92, 1.0, 1.0) - 1.0) < eps,
          "zoom: 1080p @100% -> 1.0");
    // 4K 27\" (~163 DPI) at 100% desktop scaling: print-styled text is
    // physically tiny -> zoom up ~1.7x.
    check(std::abs(HtmlView::fountain_default_zoom(163, 1.0, 1.0) - 1.7) < eps,
          "zoom: 4K @100% -> 1.7");
    // Same 4K panel at 200% desktop scaling: the compositor already
    // doubles everything -> stay at 1.0.
    check(std::abs(HtmlView::fountain_default_zoom(163, 2.0, 1.0) - 1.0) < eps,
          "zoom: 4K @200% -> 1.0");
    // GNOME "Large Text" (1.25) raises the default proportionally.
    check(std::abs(HtmlView::fountain_default_zoom(163, 2.0, 1.25) - 1.05) < eps,
          "zoom: text-scaling-factor applied");
    // Unknown physical size (dpi <= 0) assumes standard density.
    check(std::abs(HtmlView::fountain_default_zoom(0, 1.0, 1.0) - 1.0) < eps,
          "zoom: unknown dpi -> 1.0");
    // Clamped to [1.0, 3.0].
    check(std::abs(HtmlView::fountain_default_zoom(600, 1.0, 1.0) - 3.0) < eps,
          "zoom: clamped at 3.0");
    check(std::abs(HtmlView::fountain_default_zoom(30, 1.0, 1.0) - 1.0) < eps,
          "zoom: clamped at 1.0");
    // Snapped to 5% steps.
    const double z = HtmlView::fountain_default_zoom(150, 1.0, 1.0);
    check(std::abs(z * 20.0 - std::round(z * 20.0)) < 1e-6,
          "zoom: snapped to 5% steps");
}

void test_browser_device_tool_schema() {
    std::cout << "test_browser_device_tool_schema\n";
    monkeybyte::AppUiTool tool;
    const auto definition = tool.get_definition().dump();
    check(definition.find("browser.device") != std::string::npos,
          "device presets: app_ui_control advertises browser.device");
    for (const char* command : {"terminal.list", "terminal.open", "terminal.send",
                                "terminal.read", "terminal.screenshot",
                                "terminal.close"})
        check(definition.find(command) != std::string::npos,
              std::string("terminal controls: schema advertises ") + command);
    check(definition.find("same auto-approve") != std::string::npos &&
              definition.find("execute_bash") != std::string::npos &&
              definition.find("Send Once") == std::string::npos,
          "terminal controls: schema states execute_bash approval semantics");
    check(definition.find("iphone-14-15") != std::string::npos,
          "device presets: tool schema includes a stable preset example");
    const auto presets = monkeybyte::HtmlView::device_presets();
    check(presets.size() == 14, "device presets: complete menu is exposed");
    std::unordered_set<std::string> ids;
    for (const auto& preset : presets) {
        ids.insert(preset.id);
        check(preset.width > 0 && preset.height > 0,
              std::string("device presets: positive dimensions for ") + preset.id);
    }
    check(ids.size() == presets.size(), "device presets: IDs are unique");
}

struct BrowserEvalOutcome {
    std::atomic<bool> done{false};
    std::string json;
    std::string error;
};

nlohmann::json browser_eval_json(WebKitWebView* view,
                                 const std::string& script) {
    auto outcome = std::make_shared<BrowserEvalOutcome>();
    webkit_web_view_evaluate_javascript(
        view, script.c_str(), -1, nullptr, nullptr, nullptr,
        [](GObject* object, GAsyncResult* result, gpointer data) {
            const std::unique_ptr<std::shared_ptr<BrowserEvalOutcome>> holder(
                static_cast<std::shared_ptr<BrowserEvalOutcome>*>(data));
            auto& out = **holder;
            GError* error = nullptr;
            JSCValue* value = webkit_web_view_evaluate_javascript_finish(
                WEBKIT_WEB_VIEW(object), result, &error);
            if (error) {
                out.error = error->message;
                g_error_free(error);
            } else if (value && jsc_value_is_string(value)) {
                char* json = jsc_value_to_string(value);
                out.json = json;
                g_free(json);
            } else {
                out.error = "script did not return a string";
            }
            if (value) g_object_unref(value);
            out.done.store(true, std::memory_order_release);
        },
        new std::shared_ptr<BrowserEvalOutcome>(outcome));
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(5);
    while (!outcome->done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!outcome->done.load(std::memory_order_acquire))
        return {{"error", "browser evaluation timed out"}};
    if (!outcome->error.empty()) return {{"error", outcome->error}};
    return nlohmann::json::parse(outcome->json, nullptr,
                                 /*allow_exceptions=*/false);
}

void pump_browser_events(int milliseconds) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < deadline) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void test_cli_updates(const fs::path& root) {
    using namespace monkeybyte::updates;
    check(newer("2.10.0", "2.9.99") && !newer("2.1.0", "2.1.0") &&
          !newer("0.12.0", "0.13.0") && !newer("2.0.0-rc1", "1.0.0") &&
          !newer("2.1.0;echo", "1.0.0"), "compare only stable numeric CLI versions");
    check(!fresh_cache(R"({"time":1})") && !fresh_cache("invalid"), "ignore stale or invalid update cache");
    auto app = Gtk::Application::create();
    if (!Gdk::Display::get_default()) return;

    const auto prefix = root / "CLI user's prefix";
    auto script = [](const fs::path& file, const std::string& body) {
        fs::create_directories(file.parent_path());
        std::ofstream(file) << "#!/bin/sh\nset -eu\n" << body << "\n";
        fs::permissions(file, fs::perms::owner_all);
    };
    const auto bin = prefix / "bin";
    const auto js = prefix / "lib/node_modules/@openai/codex/bin/codex.js";
    script(js, R"(test "$1" = --version
if test -e "$0.done"; then echo codex-cli 0.10.0; else echo codex-cli 0.9.0; fi)");
    fs::create_directories(bin);
    fs::create_symlink(js, bin / "codex");
    script(bin / "npm", R"(test "$1 $2 $3" = "install --global --prefix"
test "$4/bin/npm" = "$0"
test "$5" = "@openai/codex@latest"
/bin/sleep 1.6
: > "$4/bin/codex.done")");
    script(bin / "kimi", R"(if test "$1" = --version; then
    if test -e "$0.done"; then echo 2.10.2; else echo 2.10.1; fi
else
    test "$*" = "upgrade --yes"
    : > "$0.done"
fi)");
    std::string old_path = g_getenv("PATH");
    setenv("PATH", bin.c_str(), 1);
    monkeybyte::SettingsStore store((prefix / "updates.db").string());
    Tool codex{}, kimi{};
    codex.id = "codex";
    codex.latest = "0.10.0";
    kimi.id = "kimi";
    kimi.latest = "2.10.2";
    check(package("icarus").id.empty() && package("unknown").id.empty(),
          "Icarus and unknown executables have no package actions");
    check(package("opencode").id == "opencode" && package("opencode").path.empty(),
          "offer OpenCode independently on a fresh profile");
    auto external = package("kimi");
    check(!can_remove(external), "do not delete an externally managed executable");
    change_installation(external);
    check(fs::exists(bin / "kimi") && external.message.starts_with("Use the original"),
          "external CLI remains installed");
    auto cache = cache_versions({codex, kimi});
    store.set("cli_updates.releases", cache);
    bool busy = true;
    Gtk::Window parent;
    monkeybyte::CliUpdateWindow popup(parent, store, [&] { return busy; });
    popup.check(false);
    for (int i = 0; i < 300 && !popup.get_visible(); ++i) pump_browser_events(10);
    check(popup.get_visible() && !fs::exists(bin / "kimi.done") && !fs::exists(bin / "codex.done"),
          "startup displays available CLI updates without installing");
    auto* all = dynamic_cast<Gtk::Button*>(popup.get_child()->get_last_child()->get_last_child());
    check(all && all->get_visible() && all->get_label() == "Update all", "offer both updates");
    if (all && popup.get_visible()) {
        g_signal_emit_by_name(all->gobj(), "clicked");
        check(!popup.get_modal(), "active chat prevents CLI installation");
        busy = false;
        g_signal_emit_by_name(all->gobj(), "clicked");
        check(popup.get_modal(), "installation starts from Update all");
        auto* status = dynamic_cast<Gtk::Label*>(popup.get_child()->get_first_child());
        auto* progress = dynamic_cast<Gtk::ProgressBar*>(popup.get_child()->get_first_child()->get_next_sibling());
        check(progress && progress->get_visible() && progress->is_sensitive(), "progress appears immediately");
        pump_browser_events(1200);
        check(status && status->get_text().find("1 of 2") != Glib::ustring::npos &&
              progress && progress->get_text() != "0 s elapsed", "show active CLI and elapsed time");
        for (int i = 0; i < 500 && popup.get_modal(); ++i) pump_browser_events(10);
        check(!popup.get_modal() && !all->get_visible() && fs::exists(bin / "codex.done") &&
              fs::exists(bin / "kimi.done"), "verify both updates in the original installation prefix");
        check(progress && !progress->get_visible(), "stop progress after verification");
        for (int i = 0; i < 400 && popup.get_visible(); ++i) pump_browser_events(10);
        check(!popup.get_visible(), "dismiss verified updates automatically");
    }
    popup.hide();
    auto tools = monkeybyte::updates::check(cache);
    check(tools.size() == 3 && tools[2].id == "opencode" && tools[0].installed == "0.10.0" && tools[1].installed == "2.10.2" &&
          !tools[0].available() && !tools[1].available(), "recheck local versions even with cached releases");
    script(bin / "kimi", "if test \"$1\" = --version; then echo 2.9.0; else exit 1; fi");
    popup.check(false);
    for (int i = 0; i < 300 && !popup.get_visible(); ++i) pump_browser_events(10);
    auto* rows = popup.get_child()->get_last_child()->get_prev_sibling();
    auto* kimi_row = rows->get_first_child()->get_next_sibling();
    auto* retry = kimi_row ?
        dynamic_cast<Gtk::Button*>(kimi_row->get_last_child()) : nullptr;
    check(retry != nullptr, "offer single Kimi update");
    if (retry) {
        g_signal_emit_by_name(retry->gobj(), "clicked");
        for (int i = 0; i < 500 && popup.get_modal(); ++i) pump_browser_events(10);
        auto* status = dynamic_cast<Gtk::Label*>(popup.get_child()->get_first_child());
        check(popup.get_visible() && !popup.get_modal() && status &&
              status->get_text().find("verified") != Glib::ustring::npos &&
              rows->is_sensitive(), "leave failed update details and retry available");
    }
    popup.hide();
    tools[1].latest = "2.11.0";
    update(tools[1]);
    check(tools[1].message.starts_with("Installation changed"), "reject a stale update action");
    tools = monkeybyte::updates::check(cache);
    update(tools[1]);
    check(tools[1].available() && tools[1].message.starts_with("Update not verified"),
          "installer failure retains the previous version and retry action");
    script(bin / "kimi", "if test \"$1\" = --version; then echo 2.9.0; fi");
    const auto oc = prefix / "lib/node_modules/opencode-ai/bin/opencode.exe";
    script(oc, R"(test "$1" = --version
if test -e "$0.done"; then echo 1.19.6; else echo 1.19.5; fi)");
    fs::create_symlink(oc, bin / "opencode");
    script(bin / "npm", R"(test "$1 $2 $3" = "install --global --prefix"
test "$4/bin/npm" = "$0"
test "$5" = "opencode-ai@latest"
: > "$4/bin/opencode.done")");
    auto open_code = package("opencode");
    open_code.installed = "1.19.5";
    open_code.latest = "1.19.6";
    check(update(open_code) && open_code.installed == "1.19.6", "update OpenCode in its npm prefix");
    bool verifying = false;
    check(!update(tools[1], [&] { verifying = true; }) && verifying &&
          tools[1].available() && tools[1].message.starts_with("Installed version is still below"),
          "a successful installer exit alone cannot confirm the update");
    setenv("PATH", old_path.c_str(), 1);
}

void settle_browser(WebKitWebView* view) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(5);
    while (webkit_web_view_is_loading(view) &&
           std::chrono::steady_clock::now() < deadline)
        pump_browser_events(10);
    pump_browser_events(100);
}

void test_markdown_preview_reload() {
    std::cout << "test_markdown_preview_reload\n";
    auto app = Gtk::Application::create();
    if (!Gdk::Display::get_default()) {
        std::cout << "  skip: Markdown preview reload (no display)\n";
        return;
    }
    const auto dir = make_temp_dir("markdown_preview_reload");
    const auto image = dir / "shot.svg";
    const auto write_image = [&](int width) {
        std::ofstream out(image);
        out << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\""
            << width << "\" height=\"7\"><rect width=\"" << width
            << "\" height=\"7\" fill=\"red\"/></svg>";
    };
    write_image(11);

    Gtk::Window window;
    auto* page = monkeybyte::HtmlView::create_markdown(
        "# Before\n\n![screenshot](shot.svg)", dir.string(), true);
    window.set_child(*page);
    window.show();
    check(WEBKIT_IS_WEB_VIEW(page->gobj()),
          "Markdown reload: document page owns a WebKit view");
    auto* view = WEBKIT_WEB_VIEW(page->gobj());
    settle_browser(view);
    auto rendered = browser_eval_json(
        view, "JSON.stringify({text: document.body.innerText,"
              " width: document.images[0].naturalWidth})");
    check(rendered.value("text", "").find("Before") != std::string::npos &&
              rendered.value("width", 0) == 11,
          "Markdown reload: initial document and relative image load");

    write_image(22);
    check(monkeybyte::HtmlView::reload_markdown(
              *page, "# After\n\n![screenshot](shot.svg)", dir.string(), false),
          "Markdown reload: existing page accepts updated source");
    settle_browser(view);
    rendered = browser_eval_json(
        view, "JSON.stringify({text: document.body.innerText,"
              " width: document.images[0].naturalWidth})");
    check(rendered.value("text", "").find("After") != std::string::npos &&
              rendered.value("text", "").find("Before") == std::string::npos,
          "Markdown reload: updated Markdown replaces the old document");
    check(rendered.value("width", 0) == 22,
          "Markdown reload: changed screenshot is read again from disk");

    Gtk::Box not_a_preview;
    check(!monkeybyte::HtmlView::reload_markdown(
              not_a_preview, "# Nope", dir.string(), true),
          "Markdown reload: rejects a non-preview widget");
    window.hide();
    pump_browser_events(20);
    fs::remove_all(dir);
}

nlohmann::json browser_viewport_metrics(WebKitWebView* view) {
    return browser_eval_json(
        view,
        "JSON.stringify({width: window.innerWidth, height: window.innerHeight,"
        " userAgent: navigator.userAgent})");
}

void test_browser_device_viewport() {
    std::cout << "test_browser_device_viewport\n";
    auto app = Gtk::Application::create();
    if (!Gdk::Display::get_default()) {
        std::cout << "  skip: browser device viewport (no display)\n";
        return;
    }
    Gtk::Window window;
    window.set_default_size(900, 700);
    auto* page = monkeybyte::HtmlView::create_browser(
        "data:text/html,<title>Viewport test</title><p>responsive</p>");
    window.set_child(*page);
    window.show();
    auto* view = monkeybyte::HtmlView::browser_view_of(page);
    check(view != nullptr, "device viewport: WebKit view exists");
    if (!view) {
        window.hide();
        return;
    }
    settle_browser(view);
    const auto initial = monkeybyte::HtmlView::device_size(view);
    check(initial && initial->width == 0 && initial->height == 0 &&
              initial->preset.empty(),
          "device viewport: starts in Fit to Window mode");

    const auto phone = monkeybyte::HtmlView::set_device_preset(
        view, "iphone-14-15");
    check(phone && phone->width == 390 && phone->height == 844 &&
              phone->preset == "iphone-14-15" && !phone->rotated,
          "device viewport: stable ID selects iPhone preset");
    settle_browser(view);
    auto metrics = browser_viewport_metrics(view);
    check(metrics.value("width", 0) == 390 &&
              metrics.value("height", 0) == 844,
          "device viewport: iPhone preset changes real WebKit dimensions");
    check(metrics.value("userAgent", "").find("iPhone") != std::string::npos,
          "device viewport: phone preset applies mobile User-Agent");

    const auto rotated = monkeybyte::HtmlView::rotate_device(view);
    check(rotated && rotated->width == 844 && rotated->height == 390 &&
              rotated->rotated,
          "device viewport: rotate swaps selected dimensions");
    settle_browser(view);
    metrics = browser_viewport_metrics(view);
    check(metrics.value("width", 0) == 844 &&
              metrics.value("height", 0) == 390,
          "device viewport: rotation changes real WebKit dimensions");

    const auto desktop = monkeybyte::HtmlView::set_device_preset(
        view, "desktop-1920x1080");
    check(desktop && desktop->width == 1920 && desktop->height == 1080,
          "device viewport: desktop preset is selectable");
    settle_browser(view);
    metrics = browser_viewport_metrics(view);
    check(metrics.value("width", 0) == 1920 &&
              metrics.value("height", 0) == 1080,
          "device viewport: large desktop uses a scrollable full-size viewport");
    check(metrics.value("userAgent", "").find("Mobile") == std::string::npos,
          "device viewport: desktop preset restores desktop User-Agent");

    const auto fitted = monkeybyte::HtmlView::fit_device_to_window(view);
    check(fitted && fitted->width == 0 && fitted->height == 0 &&
              fitted->preset.empty() && !fitted->rotated,
          "device viewport: Fit to Window clears fixed preset state");
    settle_browser(view);
    metrics = browser_viewport_metrics(view);
    check(metrics.value("width", 0) > 0 &&
              metrics.value("width", 0) < 1920,
          "device viewport: Fit to Window restores the allocated tab width");

    const auto invalid = monkeybyte::HtmlView::set_device_preset(
        view, "not-a-device");
    check(!invalid && invalid.error().find("unknown device preset") !=
                          std::string::npos,
          "device viewport: unknown preset returns a clear error");
    const auto rotate_fit = monkeybyte::HtmlView::rotate_device(view);
    check(!rotate_fit && rotate_fit.error().find("select a preset") !=
                              std::string::npos,
          "device viewport: rotating Fit to Window explains the required action");
    window.hide();
    pump_browser_events(20);
}

void test_browser_long_url_layout() {
    auto app = Gtk::Application::create();
    if (!Gdk::Display::get_default()) {
        std::cout << "  skip: browser long URL layout (no display)\n";
        return;
    }
    auto* page = monkeybyte::HtmlView::create_browser("");
    auto* nav = dynamic_cast<Gtk::Box*>(page->get_first_child());
    check(nav != nullptr, "browser layout: navigation bar exists");
    if (!nav) return;
    Gtk::Entry* address = nullptr;
    for (auto* child = nav->get_first_child(); child;
         child = child->get_next_sibling()) {
        address = dynamic_cast<Gtk::Entry*>(child);
        if (address) break;
    }
    check(address != nullptr, "browser layout: address entry exists");
    if (!address) return;
    address->set_text("https://example.test/" + std::string(4000, 'x'));
    const auto width =
        page->measure(Gtk::Orientation::HORIZONTAL, -1);
    std::cout << "  browser long URL width: minimum=" << width.sizes.minimum
              << " natural=" << width.sizes.natural << '\n';
    check(width.sizes.natural <= 600,
          "browser layout: long URL cannot force a wide editor page");
    delete page;
}

void test_browser_console_capture_is_bounded() {
    auto app = Gtk::Application::create();
    if (!Gdk::Display::get_default()) {
        std::cout << "  skip: browser console bounds (no display)\n";
        return;
    }
    Gtk::Window window;
    auto* page = monkeybyte::HtmlView::create_browser(
        "data:text/html,<script>"
        "for(let i=0;i<250;i++)console.log('message-'+i);"
        "console.log('x'.repeat(20000))"
        "</script>");
    window.set_child(*page);
    window.show();
    auto* view = monkeybyte::HtmlView::browser_view_of(page);
    check(view != nullptr, "browser console: WebKit view exists");
    if (!view) {
        window.hide();
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(5);
    auto entries = monkeybyte::HtmlView::console_entries(view);
    while (entries.empty() && std::chrono::steady_clock::now() < deadline) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        entries = monkeybyte::HtmlView::console_entries(view);
    }
    check(entries.size() == 101,
          "browser console: burst is batched and capped at 100 entries");
    check(!entries.empty() && entries.front().level == "warn" &&
              entries.front().text.find("dropped 151") != std::string::npos,
          "browser console: dropped burst messages are reported");
    check(!entries.empty() && entries.back().text.size() <= 16 * 1024 + 3,
          "browser console: oversized message text is bounded");
    monkeybyte::HtmlView::clear_console(view);
    check(monkeybyte::HtmlView::console_entries(view).empty(),
          "browser console: existing clear command still empties capture");
    window.hide();
}

void test_bundled_voice_icons() {
    std::cout << "test_bundled_voice_icons\n";
    static constexpr const char* names[] = {
        "mb-microphone-symbolic",
        "mb-record-symbolic",
        "mb-synchronizing-symbolic",
        "mb-volume-muted-symbolic",
        "mb-volume-low-symbolic",
        "mb-volume-high-symbolic",
    };
    const fs::path icon_dir = monkeybyte::ThemeManager::data_dir() + "/icons";
    for (const char* name : names) {
        check(fs::is_regular_file(icon_dir / (std::string(name) + ".svg")),
              std::string("voice icon is bundled: ") + name);
    }

    auto app = Gtk::Application::create();
    auto display = Gdk::Display::get_default();
    if (!display) {
        std::cout << "  skip: voice icon lookup (no display)\n";
        return;
    }
    auto theme = Gtk::IconTheme::create();
    theme->add_search_path(icon_dir.string());

    // Reproduce a minimal container: a configured theme with no system icon
    // files. App-private search paths must still resolve every voice control.
    // This must be an independent instance; GTK rejects theme-name changes on
    // the display singleton, which would make this check a false positive.
    static constexpr const char* missing_theme =
        "monkeybyte-test-no-system-icons";
    theme->set_theme_name(missing_theme);
    check(theme->get_theme_name() == missing_theme,
          "voice icon test uses a missing host theme");
    for (const char* name : names) {
        check(theme->has_icon(name),
              std::string("voice icon resolves without host theme: ") + name);
    }
}

void test_activity_bar_theme_borders() {
    auto app = Gtk::Application::create();
    auto display = Gdk::Display::get_default();
    if (!display) {
        std::cout << "  skip: activity bar theme borders (no display)\n";
        return;
    }

    const auto pump = [](int milliseconds) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(milliseconds);
        while (std::chrono::steady_clock::now() < deadline) {
            while (g_main_context_iteration(nullptr, FALSE)) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    for (const std::string theme : {"dark", "light"}) {
        auto provider = Gtk::CssProvider::create();
        provider->load_from_path(monkeybyte::ThemeManager::data_dir() +
                                 "/theme/" + theme + ".css");
        Gtk::StyleContext::add_provider_for_display(
            display, provider, GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

        Gtk::Window window;
        auto* bar = Gtk::make_managed<monkeybyte::ActivityBar>();
        window.set_child(*bar);
        window.show();
        pump(50);

        std::vector<Gtk::Button*> buttons;
        for (auto* child = bar->get_first_child(); child;
             child = child->get_next_sibling()) {
            if (auto* button = dynamic_cast<Gtk::Button*>(child))
                buttons.push_back(button);
        }
        check(buttons.size() == 4, theme + " activity bar: four icon buttons");
        if (buttons.size() != 4) {
            window.hide();
            Gtk::StyleContext::remove_provider_for_display(display, provider);
            continue;
        }

        for (std::size_t selected = 0; selected < buttons.size(); ++selected) {
            bar->set_active(static_cast<monkeybyte::ActivityBar::Panel>(selected));
            buttons[selected]->grab_focus();
            pump(10);
            for (std::size_t index = 0; index < buttons.size(); ++index) {
                const auto& button = *buttons[index];
                const auto& classes = button.get_css_classes();
                const bool active = std::find(classes.begin(), classes.end(),
                                              "active") != classes.end();
                check(active == (index == selected),
                      theme + " activity bar: exactly the selected button is active");
                const auto border = button.get_style_context()->get_border();
                check(border.get_left() == 1 && border.get_right() == 1 &&
                          border.get_top() == 1 && border.get_bottom() == 1,
                      theme + " activity bar: focused selection has four equal borders");
            }
        }
        window.hide();
        Gtk::StyleContext::remove_provider_for_display(display, provider);
    }
}

void test_scroll_pin_kinetic_cancel() {
    auto app = Gtk::Application::create();
    if (!Gdk::Display::get_default()) {
        std::cout << "  skip: scroll pin kinetic cancellation (no display)\n";
        return;
    }
    Gtk::Window window;
    auto* scroller = Gtk::make_managed<Gtk::ScrolledWindow>();
    auto* content = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL);
    content->set_size_request(400, 2000);
    scroller->set_size_request(400, 300);
    scroller->set_child(*content);
    window.set_child(*scroller);
    window.show();

    auto pump = [](int milliseconds) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(milliseconds);
        while (std::chrono::steady_clock::now() < deadline) {
            while (g_main_context_iteration(nullptr, FALSE)) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    pump(100);
    auto adj = scroller->get_vadjustment();
    adj->set_value(adj->get_upper() - adj->get_page_size());
    pump(30);
    const double initial = adj->get_value();
    check(initial > 0, "scroll pin: tall content starts above zero");

    // Drive GTK's own scroll/deceleration controllers, not a synthetic
    // adjustment write. This reproduces the production failure where the
    // deceleration tick moves the viewport again after a forced pin.
    auto* controllers = gtk_widget_observe_controllers(GTK_WIDGET(scroller->gobj()));
    const guint count = g_list_model_get_n_items(controllers);
    for (guint i = 0; i < count; ++i) {
        auto* item = g_list_model_get_item(controllers, i);
        auto* controller = GTK_EVENT_CONTROLLER(item);
        if (GTK_IS_EVENT_CONTROLLER_SCROLL(controller) &&
            gtk_event_controller_get_propagation_phase(controller) != GTK_PHASE_CAPTURE) {
            g_signal_emit_by_name(controller, "scroll-begin");
            gboolean handled = false;
            g_signal_emit_by_name(controller, "scroll", 0.0, -10.0, &handled);
        }
        g_object_unref(item);
    }
    for (guint i = 0; i < count; ++i) {
        auto* item = g_list_model_get_item(controllers, i);
        auto* controller = GTK_EVENT_CONTROLLER(item);
        if (GTK_IS_EVENT_CONTROLLER_SCROLL(controller) &&
            gtk_event_controller_get_propagation_phase(controller) == GTK_PHASE_CAPTURE)
            g_signal_emit_by_name(controller, "decelerate", 0.0, -800.0);
        g_object_unref(item);
    }
    pump(20);
    check(adj->get_value() < initial - 1.0,
          "scroll pin: GTK deceleration is active before cancellation");

    monkeybyte::cancel_scroller_deceleration(*scroller);
    const double target = adj->get_upper() - adj->get_page_size();
    adj->set_value(target);
    pump(300);
    check(std::abs(adj->get_value() - target) < 0.01,
          "scroll pin: deceleration cannot override the pinned bottom");
    check(scroller->get_kinetic_scrolling(),
          "scroll pin: kinetic scrolling setting is restored");

    window.hide();
    pump(20);
}

void test_tool_result_policy() {
    std::cout << "Tool result policy\n";
    using monkeybyte::tool_result::BackgroundCallRegistry;
    using monkeybyte::tool_result::succeeded;
    using nlohmann::json;

    check(succeeded(json{{"status", "success"}, {"exit_code", 0}}),
          "tool cards: synchronous zero exit succeeds");
    check(!succeeded(json{{"status", "error"}, {"exit_code", 7}}),
          "tool cards: synchronous nonzero exit fails");
    check(!succeeded(json{{"status", "success"}, {"exit_code", 9}}),
          "tool cards: nonzero exit fails even with inconsistent status");
    check(!succeeded(json{{"status", "error"}, {"signaled", true},
                          {"exit_code", -1}}),
          "tool cards: signaled background process fails");
    check(!succeeded(json{{"success", false}, {"status", "success"}}),
          "tool cards: explicit success false wins");
    check(!succeeded(json{{"error", "backend failure"}}),
          "tool cards: error key fails");
    check(succeeded(json{{"status", "success"}, {"stopped", true},
                         {"exit_code", 0}}),
          "tool cards: requested background stop is a successful stop");

    BackgroundCallRegistry registry;
    registry.add("bg_test_1", "call_original");
    registry.add("bg_test_2", "call_other");
    const auto first = registry.take_call_id("bg_test_1");
    check(first && *first == "call_original",
          "tool cards: process ID resolves the original call ID");
    check(!registry.take_call_id("bg_test_1"),
          "tool cards: completion finalizes a call only once");
    const auto second = registry.take_call_id("bg_test_2");
    check(second && *second == "call_other",
          "tool cards: concurrent process IDs remain independent");
    check(!registry.take_call_id("bg_missing"),
          "tool cards: unknown process completion cannot target another call");
}

void test_chat_media() {
    namespace media = monkeybyte::media;
    using nlohmann::json;
    const auto dir = make_temp_dir("chat_media");
    const auto root = dir / "project";
    fs::create_directories(root);
    const auto image = root / "a (1).png";
    std::ofstream(image) << "\x89PNG\r\n\x1a\n" "signature";
    fs::copy_file(image,dir / "outside.png");
    fs::create_symlink(dir / "outside.png",root / "escape.png");
    std::ofstream(root / "fake.mp4") << "not a video at all";
    check(!media::resolve(root,"escape.png") && !media::resolve(root,"../outside.png") &&
          !media::resolve(root,"fake.mp4") && !media::resolve(root,"https://invalid/image.png"),
          "media rejects symlink escapes, traversal, forged types and remote URLs");
    media::Seen seen;
    auto refs = media::references(root,
        "`![skip](a (1).png)`\n```md\n![skip](a (1).png)\n```\n"
        "![first](a%20%281%29.png)\n[second](a (1).png)",seen);
    check(refs.size() == 2 && refs[0].caption == "first" && !refs[0].duplicate &&
          refs[1].duplicate, "media parses balanced local links outside code and deduplicates");
    char shared[] = "/workspace/mb-shared-XXXXXX";
    if (g_mkdtemp(shared)) {
        const fs::path projects(shared);
        const auto first = projects / "first";
        const auto other = projects / "other" / "build" / "review" / "Colour.png";
        fs::create_directory(first);
        fs::create_directories(other.parent_path());
        fs::copy_file(image, other);
        media::Seen shared_seen;
        const auto links = media::references(first,
            "![absolute](" + other.string() + ") [file](file://" + other.string() +
            ") [sandbox](sandbox:" + other.string() + ") [relative](../other/build/review/Colour.png)",
            shared_seen);
        check(links.size() == 4 && links.front().file.path == other && shared_seen.size() == 1 &&
              !media::presentation(first, {{"path",other.string()}}).empty(),
              "Markdown and show_media resolve sibling projects across the shared workspace");
        fs::create_symlink(dir / "outside.png", first / "escape.png");
        check(!media::resolve(first, "escape.png"), "ordinary workspace links check canonical targets");
        fs::remove_all(projects);
    }
    json args = {{"path",image.string()},{"title","Demo"},{"caption","Preview"}};
    const auto display = media::presentation(root,args);
    check(display.starts_with("![Demo — Preview]") && media::completed(root,
          {{"type","mcpToolCall"},{"server","monkeybyte"},{"tool","show_media"},
           {"status","completed"},{"arguments",args}},false) == display,
          "show_media restores the original caption from successful calls");
    json viewed = {{"type","imageView"},{"path",image.string()}};
    check(media::completed(root,viewed,false).empty() && !media::completed(root,viewed,true).empty(),
          "intermediate views require opt-in");
    json generated = {{"type","imageGeneration"},{"savedPath",image.string()},{"result","invalid"}};
    auto saved = media::completed(root,generated,false);
    check(saved.starts_with("![Generated image]"), "generation uses saved path first");
    generated["status"] = "failed";
    check(media::completed(root,generated,false).empty(),"failed generation produces no preview");
    const std::string encoded = "iVBORw0KGgpzaWduYXR1cmU=";
    json mcp = {{"type","mcpToolCall"},{"result",{{"content",json::array({
        {{"type","image"},{"mimeType","image/png"},{"data",encoded}}})}}}};
    json output = {{"type","functionCallOutput"},{"output",json::array({
        {{"type","input_image"},{"image_url","data:image/png;base64,"+encoded}}})}};
    auto cached = media::completed(root,mcp,false);
    check(cached.starts_with("![Image]") && cached == media::completed(root,output,false)
          && cached.find(encoded) == std::string::npos,
          "MCP and function images share a cache path without leaking encoded content");
    monkeybyte::ConversationModel model;
    model.set_workspace(root);
    model.append_assistant_delta(saved);
    check(model.item_at(0)->previews.empty(),"streaming avoids repeated decodes");
    model.finalize_active_assistant();
    model.append_assistant(display);
    check(model.item_at(0)->previews.size() == 1 && model.item_at(1)->previews.at(0).duplicate,
          "native and Markdown references share a turn");
    model.replace_history(std::vector<workbench::HistoryEntry>{
        {"assistant",display,{},{}},{"user","again",{},{}},{"assistant",saved,{},{}}});
    check(!model.item_at(2)->previews.at(0).duplicate,"history deduplication resets per turn");
    fs::remove_all(dir);
}

void test_conversation_model() {
    using monkeybyte::ConversationKind;
    using monkeybyte::ConversationModel;
    using monkeybyte::ToolInfo;

    ConversationModel model;
    check(model.size() == 1 && model.message_count() == 0 &&
              model.user_turns() == 0,
          "conversation starts with one welcome row and zero messages");
    const auto welcome_id = model.item_at(0)->id;

    const auto user_id = model.append_user("hello", "user:test", "now");
    check(model.size() == 1 && model.item_at(0)->id == user_id &&
              model.item_at(0)->id != welcome_id &&
              model.item_at(0)->kind == ConversationKind::User &&
              model.item_at(0)->source == "user:test" &&
              model.item_at(0)->received_at == "now",
          "first user row replaces welcome and keeps origin metadata");
    check(model.user_turns() == 1 && model.message_count() == 1,
          "user row updates conversation counts");

    const auto revision = model.revision();
    const auto assistant_id = model.ensure_active_assistant();
    check(assistant_id == model.ensure_active_assistant() &&
              model.active_assistant_id() == assistant_id,
          "active assistant identity is stable across streaming binds");
    model.append_assistant_delta("Hello");
    model.append_assistant_delta(" **world**");
    check(model.item_at(1)->text == "Hello **world**" &&
              model.item_at(1)->streaming &&
              model.revision() > revision,
          "streaming deltas mutate the logical row and advance revisions");
    model.finalize_active_assistant();
    const auto finalized_revision = model.revision();
    model.finalize_active_assistant();
    check(!model.item_at(1)->streaming &&
              model.active_assistant_id() == 0 &&
              model.message_count() == 2 &&
              model.revision() == finalized_revision,
          "assistant finalization is idempotent and counted once");

    ToolInfo tool;
    tool.id = "call-1";
    tool.name = "execute_bash";
    tool.args = R"({"command":"printf ok"})";
    tool.status = "running";
    const auto tool_id = model.append_tool(tool);
    tool.live_output = "partial";
    tool.status = "working";
    check(model.update_tool(tool) && model.item_at(2)->id == tool_id &&
              model.item_at(2)->tool.live_output == "partial" &&
              model.item_at(2)->tool.args == tool.args,
          "tool updates retain identity and ordered row contents");
    tool.done = true;
    tool.success = true;
    tool.result = "ok";
    tool.status = "done";
    check(model.update_tool(tool) && model.item_at(2)->tool.done &&
              model.item_at(2)->tool.success &&
              model.item_at(2)->tool.result == "ok",
          "tool completion replaces running state in the same row");
    ToolInfo unknown;
    unknown.id = "missing";
    check(!model.update_tool(unknown),
          "unknown tool update is rejected without creating a row");

    model.append_info("Context compressed");
    model.append_assistant("Summary", "system:context-status");
    check(model.size() == 5 && model.message_count() == 3 &&
              model.user_turns() == 1 &&
              model.item_at(2)->kind == ConversationKind::Tool &&
              model.item_at(3)->kind == ConversationKind::Info &&
              model.item_at(4)->kind == ConversationKind::Assistant,
          "info notices do not affect counts and assistant summaries stay ordered");

    std::vector<workbench::HistoryEntry> history;
    history.push_back({"system", "persistent instructions", "", ""});
    for (int i = 0; i < 3000; ++i) {
        const bool user = i % 2 == 0;
        history.push_back({user ? "user" : "assistant",
                           "message-" + std::to_string(i),
                           user ? "user:test" : "", "timestamp"});
    }
    history.push_back({"assistant", "", "", ""});
    model.replace_history(history);
    check(model.size() == 3000 && model.message_count() == 3000 &&
              model.user_turns() == 1500 &&
              model.item_at(0)->text == "message-0" &&
              model.item_at(2999)->text == "message-2999",
          "3,000-message history projection preserves every logical row");
    check(model.item_at(0)->source == "user:test" &&
              model.item_at(0)->received_at == "timestamp" &&
              model.item_at(2999)->id > assistant_id,
          "history projection preserves metadata and monotonic IDs");

    const auto old_latest_id = model.item_at(2999)->id;
    model.clear();
    check(model.size() == 1 && model.user_turns() == 0 &&
              model.message_count() == 0 &&
              model.item_at(0)->kind == ConversationKind::Welcome &&
              model.item_at(0)->id > old_latest_id,
          "clear resets counts and welcome without reusing stable IDs");
}

void test_chat_drain_policy() {
    std::cout << "Chat drain policy\n";
    using monkeybyte::chat_drain::Action;
    using monkeybyte::chat_drain::Snapshot;
    using monkeybyte::chat_drain::choose;

    // Background jobs never create a special waiting state. A follow-up Send
    // and an Agent-owned completion wake use the ordinary drain priorities.
    Snapshot queued{.queued_sends = 1, .pending_steers = 1};
    check(choose(queued) == Action::SubmitQueuedSend,
          "queued Send runs without waiting for background output");

    Snapshot agent_only{.agent_sends = 1};
    check(choose(agent_only) == Action::RunPending,
          "worker consumes an Agent-side queued Send");

    Snapshot ordinary{.turn_requested = true};
    check(choose(ordinary) == Action::RunPending,
          "ordinary background completion wake starts a turn");
    ordinary.error = true;
    check(choose(ordinary) == Action::Rest,
          "errors stop the drain regardless of pending work");
}

void test_version() {
    std::cout << "Version\n";
    check(monkeybyte::is_version_flag("-V"), "short version flag");
    check(monkeybyte::is_version_flag("--version"), "long version flag");
    check(!monkeybyte::is_version_flag("-v"), "lowercase v is not a version flag");
    check(!monkeybyte::is_version_flag("workspace"), "workspace is not a version flag");
    check(monkeybyte::app_title() == "MonkeyByte " MONKEYBYTE_VERSION,
          "title contains the application version");
    check(monkeybyte::app_title("project") ==
              "MonkeyByte " MONKEYBYTE_VERSION " — project",
          "title preserves the workspace name");
}

static void test_context_status() {
    workbench::AgentStats stats;
    stats.cli = "icarus";
    stats.response_tokens = stats.total_tokens = 48000;
    check(monkeybyte::format_context_status(stats).empty(), "Unknown context capacity hidden");
    stats.max_context_size = 128000;
    check(monkeybyte::format_context_status(stats) == "Context 38%", "Local context usage");
    stats.total_tokens = 16000;
    check(monkeybyte::format_context_status(stats) == "Context ~13%", "Compacted context is estimated");
    stats.total_tokens = 300;
    check(monkeybyte::format_context_status(stats) == "Context <1%", "Small context is not zero");
    stats.cli = "codex";
    check(monkeybyte::format_context_status(stats).empty(), "External CLI keeps its own display");
}

static void test_vault_broker() {
    using Broker = monkeybyte::VaultBroker;
    using Json = nlohmann::json;
    const auto dir = make_temp_dir("vault_broker");
    workbench::SecretsVault vault(workbench::SettingsStore::for_home(dir), dir / "vault.key");
    check(Broker::auto_approve("icarus", {{"autoApprove", true}}), "Icarus auto approval");
    check(Broker::auto_approve("kimi", {{"permissionMode", "auto"}}), "Kimi never ask");
    check(!Broker::auto_approve("kimi", {{"permissionMode", "yolo"}}), "Kimi sensitive approval");
    check(Broker::auto_approve("codex", {{"approvalPolicy", "never"}}), "Codex never ask");
    check(!Broker::auto_approve("icarus", Json::object()), "default asks");
    Json request = {{"action", "store"}, {"name", "sample"}, {"kind", "login"},
                    {"fields", {{"username", "alice"}, {"password", "private-value"}}}};
    auto run = [&](bool allow) {
        return Broker::run(request, [&](const std::string &question) {
            check(!question.contains("private-value"), "no password in prompt");
            return allow;
        }, vault);
    };
    check(run(false).contains("error") && !vault.exists("sample"), "deny creation");
    check(run(true) == Json{{"ok", true}}, "create without echo");
    request = {{"action", "edit"}, {"name", "sample"}, {"fields", {{"username", "bob"}}}};
    check(run(true).value("ok", false), "merge edit");
    request = {{"action", "get"}, {"name", "sample"}};
    check(run(false).contains("error"), "deny disclosure");
    check(run(true).at("fields") == Json{{"username", "bob"}, {"password", "private-value"}},
          "get merged fields");
    request["action"] = "delete";
    check(run(false).contains("error") && vault.exists("sample"), "deny deletion");
    check(run(true).value("ok", false) && !vault.exists("sample"), "delete");
    fs::remove_all(dir);
}

void test_goals() {
    const auto file = make_temp_dir("goals") / "goals.json";
    workbench::Goals book(file, true);
    check(book.command("/goal create MVP").has_value() && book.active(), "create native goal");
    check(!book.command("/goal MVP"), "reject silent overwrite");
    check(!book.command("clear the cache"), "reject ambiguous destructive command");
    check(book.command("next test").has_value() && book.command("next document").has_value(), "queue");
    auto moved = book.command("move 1 2");
    check(moved && moved->at("queue").at(0) == "document", "reorder to last");
    check(!book.command("move 1 3") && !book.command("remove 0"), "check queue bounds");
    workbench::Goals restart(file, true);
    check(restart.current()["status"] == "paused" && !restart.advance(), "no implicit restart");
    check(!restart.command("budget -1") && restart.command("budget 9000").has_value(), "budget");
    check(restart.command("resume").has_value(), "resume");
    auto complete = restart.current();
    complete["status"] = "complete";
    check(restart.observe(complete).has_value() && restart.advance(), "advance after completion");
    check(!restart.command(
              "start", [](auto&, auto&) -> workbench::Goals::Result { return std::unexpected("offline"); }) &&
              restart.advance(),
          "rejected operation preserves queue");
    auto result = restart.command("start");
    check(result && result->at("goal")["objective"] == "document" &&
              result->at("history")[0]["status"] == "complete",
          "start next and archive");
    check(restart.command("cancel").has_value() && !restart.advance(), "cancel stops queue");
    auto reused = restart.command("reuse 1");
    check(reused && reused->at("queue").size() == 2, "reuse history");
    std::ofstream(file) << "broken";
    workbench::Goals broken(file, true);
    check(!broken.command("create x") && fs::file_size(file) == 6, "preserve damaged file");
    fs::remove_all(file.parent_path());
}
int main() {
    // §CHIMPFLOW (2026-12-21) Deliberate synthesis and playback failures
    // must never appear in the running desktop's diagnostic log.
    char* data_home = g_dir_make_tmp("monkeybyte-unit-XXXXXX", nullptr);
    if (!data_home) return EXIT_FAILURE;
    const fs::path test_data(data_home);
    g_free(data_home);
    if (setenv("XDG_DATA_HOME", test_data.c_str(), 1) != 0) {
        fs::remove(test_data);
        return EXIT_FAILURE;
    }

    // giomm object wrapping (FileKind content-type queries) needs glibmm
    // initialized; in the app Gtk::Application does this for us.
    Glib::init();
    test_goals();
    Gio::init(); // giomm wrap table (GFileInfo, GAppInfo, …)

    test_version();
    test_vault_broker();
    test_context_status();
    test_file_service();
    test_git_service();
    test_file_kind();
    test_file_templates();
    test_project_types();
    test_chimpflow_settings_and_client();
    test_chimpflow_http_contract();
    test_wav_contract();
    test_speech_stream();
    test_audio_playback_volume();
    test_chimpflow_voice_service();
    check(fs::exists(test_data / "monkeybyte" / "monkeybyte.log"),
          "voice failures are logged in the isolated test directory");
    test_settings_store();
    test_mcp_bridge();
    test_mcp_json_import();
    test_model_bridge();
    test_model_bridge_migration();
    test_model_bridge_thinking_levels();
    test_skill_discovery();
    test_workspace_tree_logic();
    test_search_service();
    test_markdown();
    test_markdown_to_html();
    test_file_icons();
    test_conversation_model();
    test_chat_media();
    test_chat_drain_policy();
    test_tool_result_policy();
    test_html_to_text();
    test_fountain_zoom();
    test_cli_updates(test_data);
    test_markdown_preview_reload();
    test_browser_device_tool_schema();
    test_browser_device_viewport();
    test_browser_long_url_layout();
    test_browser_console_capture_is_bounded();
    test_bundled_voice_icons();
    test_activity_bar_theme_borders();
    test_scroll_pin_kinetic_cancel();
    fs::remove_all(test_data);

    std::cout << (failures == 0 ? "\nALL TESTS PASSED\n"
                                : "\n" + std::to_string(failures) + " FAILURES\n");
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
