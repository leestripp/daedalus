#pragma once
#include <stop_token>

#include <nlohmann/json.hpp>

namespace monkeybyte {

// MCP adapter for allowed MonkeyByte UiControl actions.
// The agent can move sizers, switch panels, open files, preview documents,
// open URLs in browser tabs, navigate and read back the live page text,
// and read geometry. It also manages persistent agent-owned terminal tabs;
// terminal input follows the desktop Icarus approval policy.
class AppUiTool {
public:
    static std::string get_name() { return "app_ui_control"; }

    static std::string get_description() {
        return "Control the MonkeyByte application UI: move panel sizers, "
               "switch sidebar panels, set panel widths, open files in the "
               "editor, open markdown/HTML previews of workspace files, open "
               "a URL (e.g. a local dev server you started) in a browser tab "
               "to show web-app progress, then navigate it, read the live "
               "page text back (works on JavaScript-rendered pages), run "
               "JavaScript in the page (browser.eval — DOM state, clicks, "
               "form fills), list its links (browser.links), and read "
               "captured console/page errors (browser.console) for "
               "debugging, and list/select responsive device viewport "
               "presets (browser.device) for layout testing; read the "
               "current editor text selection, replace it with editor.replace_selection (pass the returned path, revision and range with new text; unsaved), and read window geometry. "
               "Icarus only: manage persistent agent-owned terminals with "
               "terminal.list/open/read/screenshot/close/send. terminal.send "
               "uses the same auto-approve setting and desktop approval "
               "prompt as execute_bash. User-opened terminals cannot be "
               "targeted. editor.open_as opens a custom read-only "
               "Markdown/HTML preview viewer, NOT a browser tab. browser.* "
               "commands operate only on browser tabs created by browser.open "
               "and accept an optional {tab: url} arg to target one.";
    }

    static nlohmann::json get_definition() {
        nlohmann::json properties;
        properties["command"] = {
            {"type", "string"},
            {"description", "sizer.begin | sizer.delta | sizer.end | panel.width | "
                            "panel.switch | editor.open | editor.open_as | browser.open | "
                            "browser.navigate | browser.read | browser.eval | "
                            "browser.links | browser.console | browser.upload | "
                            "browser.device | browser.list | browser.close | "
                            "editor.selection | editor.replace_selection | terminal.list | terminal.open | "
                            "terminal.read | terminal.screenshot | terminal.close | "
                            "terminal.send | app.geometry | app.commands | app.capabilities | "
                            "layout.snapshot | layout.list | layout.restore | layout.lock (only the user "
                            "can unlock) | browser.snapshot | browser.screenshot | browser.wait"},
        };
        properties["args"] = {
            {"type", "object"},
            {"description",
             "Command arguments, e.g. {target:'sidebar',dx:40}, "
             "{path:'/abs/file'}, {path:'/abs/file',line:42}, "
             "{path:'/abs/file.md',mode:'markdown'}, "
             "{url:'http://localhost:3000'}, "
             "{selector:'main',max_chars:4000} for browser.read, "
             "{script:'document.title'} for browser.eval, "
             "{max_entries:50,clear:true} for browser.console, "
             "{} for browser.device preset list/current size, "
             "{preset:'iphone-14-15',rotate:false} to select a viewport, "
             "{fit:true} to fill the tab, "
             "{path:'/abs/file'} for browser.upload (queue file, then "
             "click the page's file input via browser.eval), "
             "{id:'terminal-1',input:'printf ...\n'} for terminal.send "
             "(uses Icarus desktop approval), {id:'terminal-1',max_chars:12000} for "
             "terminal.read, and {id:'terminal-1',path:'/tmp/terminal.png'} "
             "for terminal.screenshot"},
        };
        return {
            {"type", "function"},
            {"function",
             {{"name", get_name()},
              {"description", get_description()},
              {"parameters",
               {{"type", "object"},
                {"properties", properties},
                {"required", nlohmann::json::array({"command"})}}}}},
        };
    }

    static nlohmann::json run(const nlohmann::json& args, std::stop_token stop = {});
};

} // namespace monkeybyte
