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
        DesktopAction{"workspace_info", "", "Get the absolute root of the current MonkeyByte workspace.",
                      Json::object(), Json::array()},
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
