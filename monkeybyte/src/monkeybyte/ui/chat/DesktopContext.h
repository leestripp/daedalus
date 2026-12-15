#pragma once
#include <gio/gio.h>
#include "monkeybyte/backend/GitService.h"
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>

namespace monkeybyte::desktop {
using Json = nlohmann::json;

// Fixed argv only. No command interpreter or workspace-supplied executable.
inline std::optional<std::string> output(const char* const* argv, const char* input = nullptr) {
    auto flags = GSubprocessFlags(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE |
                                  (input ? G_SUBPROCESS_FLAGS_STDIN_PIPE : 0));
    auto* child = g_subprocess_newv(argv, flags, nullptr);
    if (!child)
        return {};
    char* result = nullptr;
    bool ok =
        g_subprocess_communicate_utf8(child, input, nullptr, &result, nullptr, nullptr) &&
        g_subprocess_get_if_exited(child) &&
        (g_subprocess_get_exit_status(child) == 0 || (input && g_subprocess_get_exit_status(child) == 1));
    g_object_unref(child);
    std::optional<std::string> out;
    if (ok && result)
        out = result;
    g_free(result);
    return out;
}
inline Json git_status(const std::string& root) {
    auto status = GitService::status(root);
    return {{"available", status.is_repo},
            {"branch", status.branch},
            {"modified_count", status.changes.size()},
            {"dirty", !status.changes.empty()}};
}
inline Json compare(const std::string& root, const Json& buffer, bool git) {
    std::string path = buffer.at("path");
    std::string baseline = path;
    gchar* tmp = nullptr;
    if (git) {
        auto object = "HEAD:./" + std::filesystem::path(path).lexically_relative(root).string();
        const char* argv[] = {"/usr/bin/git", "-C",           root.c_str(), "cat-file",
                              "blob",         object.c_str(), nullptr};
        auto data = output(argv);
        if (!data)
            return {{"error", "No text blob in HEAD"}};
        int fd = g_file_open_tmp("monkeybyte-XXXXXX", &tmp, nullptr);
        if (fd < 0)
            return {{"error", "Cannot create private temporary file"}};
        bool saved = write(fd, data->data(), data->size()) == ssize_t(data->size());
        close(fd);
        baseline = tmp;
        g_free(tmp);
        if (!saved) {
            unlink(baseline.c_str());
            return {{"error", "Cannot prepare baseline"}};
        }
    }
    const char* argv[] = {
        "/usr/bin/diff",  "-u", "--label", git ? "HEAD" : "disk", "--label", "editor", "--",
        baseline.c_str(), "-",  nullptr};
    auto result = output(argv, buffer.at("text").get_ref<const std::string&>().c_str());
    if (git)
        unlink(baseline.c_str());
    if (!result)
        return {{"error", "Diff unavailable"}};
    return {{"path", path}, {"diff", result->substr(0, 200000)}, {"truncated", result->size() > 200000}};
}
inline Json diagnostics(const Json& doc) {
    std::string path = doc.at("path");
    Json rows = Json::array();
    auto& text = doc.at("text").get_ref<const std::string&>();
    if (path.ends_with(".json") && !Json::accept(text))
        rows.push_back({{"message", "Invalid JSON"}, {"severity", "error"}});
    std::istringstream stream(text);
    int number = 0;
    for (std::string line; std::getline(stream, line);) {
        ++number;
        if (line.starts_with("<<<<<<< ") || line.starts_with(">>>>>>> "))
            rows.push_back({{"line", number}, {"message", "Conflict marker"}, {"severity", "warning"}});
    }
    return {{"source", "buffer checks"}, {"language_server", false}, {"diagnostics", rows}};
}
} // namespace monkeybyte::desktop
