#pragma once
#include <string_view>

namespace workbench {
struct ChatCommand {
    std::string_view name, description;
    bool available(std::string_view engine) const {
        if (engine == "opencode") return name == "/help" || name == "/status" || name == "/model";
        return name != "/review" || engine != "kimi";
    }
};
inline constexpr ChatCommand chat_commands[] = {
    {"/goal", "Show or start a goal"},
    {"/goals", "Manage goals and follow-ups"},
    {"/compact", "Summarise context"},
    {"/status", "Show usage and limits"},
    {"/model", "Choose a model"},
    {"/skills", "List session skills"},
    {"/fork", "Branch this conversation"},
    {"/review", "Review uncommitted changes"},
    {"/help", "Show chat commands"},
};
inline std::string_view chat_command(std::string_view text) {
    if (!text.starts_with('/')) return {};
    text = text.substr(0, text.find_last_not_of(" \t\r\n") + 1);
    if (text.starts_with("/goal ")) return "/goal";
    for (auto& cmd : chat_commands)
        if (cmd.name == text) return cmd.name;
    return {};
}
inline constexpr char review_prompt[] =
    "Review the uncommitted changes in this workspace, including staged, unstaged and "
    "untracked files. Do not modify anything. Report actionable defects in severity order "
    "with file and line references. State any limitations or if no defects were found.";
} // namespace workbench
