#include "monkeybyte/ui/chat/AppUiTool.h"

#include "monkeybyte/ui/UiControl.h"

namespace monkeybyte {

nlohmann::json AppUiTool::run(const nlohmann::json& args, std::stop_token stop) {
    const std::string command = args.value("command", "");
    if (command.empty()) return {{"status", "error"}, {"error", "missing command"}};
    const nlohmann::json cmd_args = args.contains("args") ? args["args"]
                                                          : nlohmann::json::object();
    auto result = UiControl::instance().execute(command, cmd_args, stop);
    result["status"] = result.contains("error") ? "error" : "ok";
    return result;
}

} // namespace monkeybyte
