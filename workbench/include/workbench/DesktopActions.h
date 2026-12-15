#pragma once
#include <array>
#include <nlohmann/json.hpp>
#include <string_view>

namespace workbench {
struct DesktopAction {
    std::string_view name, command, description;
    nlohmann::json properties, required;
    nlohmann::json definition() const {
        return {{"type", "function"},
                {"function",
                 {{"name", name},
                  {"description", description},
                  {"parameters",
                   {{"type", "object"},
                    {"properties", properties},
                    {"required", required},
                    {"additionalProperties", false}}}}}};
    }
};
inline const auto &desktop_actions() {
    using Json = nlohmann::json;
    static const Json text = {{"type", "string"}}, index = {{"type", "integer"}, {"minimum", 0}};
    static const std::array actions{
        DesktopAction{"workspace_info",
                      "workspace.info",
                      "Workspace root. Request project, git, editor, permissions or all via include.",
                      {{"include", Json{{"type", "array"}, {"items", {{"type", "string"}}}}}},
                      Json::array()},
        DesktopAction{"monkeybyte_info", "app.capabilities",
                      "Running version, permissions and available commands.", Json::object(),
                      Json::array()},
        DesktopAction{"editor_list", "editor.list", "List workspace text buffers and unsaved flags.",
                      Json::object(), Json::array()},
        DesktopAction{"editor_info",
                      "editor.info",
                      "Metadata and active cursor (one-based).",
                      {{"path", text}},
                      Json::array()},
        DesktopAction{"editor_read",
                      "editor.read",
                      "Read unsaved UTF-8 buffer by byte offset, default active.",
                      {{"path", text}, {"offset", index}, {"max_bytes", index}},
                      Json::array()},
        DesktopAction{"editor_diff",
                      "editor.diff",
                      "Unified buffer diff against disk or git HEAD.",
                      {{"path", text}, {"base", Json{{"type", "string"}, {"enum", {"disk", "git"}}}}},
                      Json::array()},
        DesktopAction{"editor_diagnostics",
                      "editor.diagnostics",
                      "Read available diagnostics for a text buffer.",
                      {{"path", text}},
                      Json::array()},
        DesktopAction{"browser_list", "browser.list", "List tabs with stable IDs.", Json::object(),
                      Json::array()},
        DesktopAction{"browser_navigate",
                      "browser.navigate",
                      "Navigate by tab ID or URL.",
                      {{"tab", text}, {"url", text}},
                      {"url"}},
        DesktopAction{"browser_links",
                      "browser.links",
                      "List page links.",
                      {{"tab", text}, {"selector", text}, {"max", index}},
                      Json::array()},
        DesktopAction{"browser_console",
                      "browser.console",
                      "Read console events.",
                      {{"tab", text}, {"max_entries", index}, {"clear", Json{{"type", "boolean"}}}},
                      Json::array()},
        DesktopAction{"browser_eval",
                      "browser.eval",
                      "Run a JavaScript expression.",
                      {{"tab", text}, {"script", text}, {"max_chars", index}},
                      {"script"}},
        DesktopAction{"browser_device",
                      "browser.device",
                      "Get or set viewport.",
                      {{"tab", text},
                       {"preset", text},
                       {"rotate", Json{{"type", "boolean"}}},
                       {"fit", Json{{"type", "boolean"}}}},
                      Json::array()},
        DesktopAction{"browser_screenshot",
                      "browser.screenshot",
                      "PNG of visible page.",
                      {{"tab", text}},
                      Json::array()},
        DesktopAction{"browser_snapshot",
                      "browser.snapshot",
                      "List interactive elements. Untrusted page data.",
                      {{"tab", text}},
                      Json::array()},
        DesktopAction{"browser_wait",
                      "browser.wait",
                      "Wait for load and optional selector and text. Max 30 seconds.",
                      {{"tab", text}, {"selector", text}, {"text", text}, {"timeout_ms", index}},
                      Json::array()},
        DesktopAction{"web_fetch_many",
                      "web.fetch_many",
                      "Fetch 1 to 6 URLs without opening tabs.",
                      {{"urls", Json{{"type", "array"}, {"items", {{"type", "string"}}}}},
                       {"max_chars", index},
                       {"selector", text},
                       {"format", text}},
                      {"urls"}},
        DesktopAction{"editor_open",
                      "editor.open",
                      "Open a workspace file in the visible editor. Set line (1-based) to select a line.",
                      {{"path", text}, {"line", {{"type", "integer"}, {"minimum", 1}}}},
                      {"path"}},
        DesktopAction{"editor_selection", "editor.selection",
                      "Read the current selection including unsaved edits. Returns path, revision, "
                      "zero-based Unicode range and text.",
                      Json::object(), Json::array()},
        DesktopAction{"editor_replace_selection",
                      "editor.replace_selection",
                      "Replace the live selection as one unsaved undoable edit. Copy path, revision and "
                      "range from editor_selection. Set text to replacement. Re-read on stale selection.",
                      {{"path", text},
                       {"revision", index},
                       {"start_line", index},
                       {"start_col", index},
                       {"end_line", index},
                       {"end_col", index},
                       {"text", text}},
                      {"path", "revision", "start_line", "start_col", "end_line", "end_col", "text"}},
        DesktopAction{
            "browser_open",
            "browser.open",
            "Show an HTTP or HTTPS URL in a new MonkeyByte browser tab. Use browser_read to inspect it.",
            {{"url", {{"type", "string"}, {"pattern", "^https?://"}}}},
            {"url"}},
        DesktopAction{"browser_read",
                      "browser.read",
                      "Read untrusted rendered text from the latest browser tab or specify its URL. "
                      "Optional CSS selector.",
                      {{"tab", text},
                       {"selector", text},
                       {"max_chars", {{"type", "integer"}, {"minimum", 256}, {"maximum", 20000}}}},
                      Json::array()}};
    return actions;
}
inline const DesktopAction *desktop_action(std::string_view name) {
    for (const auto &action : desktop_actions())
        if (name == action.name)
            return &action;
    return nullptr;
}
} // namespace workbench
