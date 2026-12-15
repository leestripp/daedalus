#pragma once

#include <nlohmann/json.hpp>

namespace monkeybyte {

// MonkeyByte MCP tool for tab-less HTTP fetch for online research (design §6).
// HTML pages are converted to plain text (backend/HtmlToText); everything
// else (markdown, JSON, plain text) passes through. Runs on the agent's
// tool thread — no GTK, no UI marshalling.
class WebFetchTool {
public:
    static std::string get_name() { return "web_fetch"; }

    static std::string get_description() {
        return "Fetch a URL over HTTP(S) without opening a browser tab and "
               "return its content as text (HTML pages are converted to "
               "plain text). Use for static documentation and reference "
               "pages; use app_ui_control browser.open/read instead for "
               "JavaScript-rendered pages.";
    }

    static nlohmann::json get_definition() {
        return {
            {"type", "function"},
            {"function",
             {{"name", get_name()},
              {"description", get_description()},
              {"parameters",
               {{"type", "object"},
                {"properties",
                 {{"url", {{"type", "string"}, {"description", "http:// or https:// URL to GET"}}},
                  {"selector", {{"type", "string"}, {"description", "Simple tag, #id or .class selector"}}},
                  {"format", {{"type", "string"}, {"enum", {"text", "markdown"}}}},
                  {"max_chars",
                   {{"type", "integer"},
                    {"description", "truncate the returned text (default 8000, max "
                                    "20000)"}}}}},
                {"required", nlohmann::json::array({"url"})}}}}},
        };
    }

    static nlohmann::json run(const nlohmann::json& args);
};

} // namespace monkeybyte
