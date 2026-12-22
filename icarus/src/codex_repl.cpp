#include <workbench/Goals.h>
#include "util.h"
#include <workbench/ChatCommands.h>
#include <daedalus/AppSession.h>
#include <unistd.h>

namespace {
std::string text_field(const nlohmann::json &obj, const char *key, const std::string &fallback = {}) {
    auto it = obj.find(key);
    return it != obj.end() && it->is_string() ? it->get<std::string>() : fallback;
}
volatile std::sig_atomic_t stopped = 0;
}
int run_codex_repl(const CliArgs &args) {
    using daedalus::AppSession;
    using nlohmann::json;
    if (args.a2a_agent_mode || args.auto_mode || args.discover_models_only ||
        !args.system_prompt_file.empty() || !args.skills_dirs.empty() || !args.daedalus_home.empty() ||
        args.clear_memory_flag || !args.agent_name.empty()) {
        std::cerr << "Native agent options cannot be used with Codex. Configure Codex separately.\n";
        return 2;
    }
    if (args.model_list_only) {
        auto list = AppSession::models(true);
        if (!list) {
            std::cerr << list.error() << '\n';
            return 1;
        }
        for (const auto &model : *list)
            std::cout << text_field(model, "model", "") << '\n';
        return 0;
    }
    std::signal(SIGINT, [](int) { stopped = 1; });
    bool streamed = false;
    json usage;
    AppSession session({.event =
                            [&](const std::string &name, const json &p) {
                                if (name == "thread/tokenUsage/updated") usage = p.at("tokenUsage");
                                else if (name == "item/completed" && p.at("item").value("type","") == "exitedReviewMode")
                                    std::cout << text_field(p.at("item"), "review");
                                else if (name == "item/agentMessage/delta") {
                                    streamed = true;
                                    std::cout << text_field(p, "delta", "") << std::flush;
                                } else if (name == "item/started" && p.contains("item")) {
                                    auto type = text_field(p["item"], "type", "");
                                    if (type == "agentMessage")
                                        streamed = false;
                                    else if (type != "userMessage")
                                        std::cerr << "[" << type << "]\n";
                                } else if (name == "item/completed" && !streamed &&
                                           p.contains("item") &&
                                           text_field(p["item"], "type", "") == "agentMessage") {
                                    std::cout << text_field(p["item"], "text", "");
                                } else if (name == "error")
                                    std::cerr << p.dump() << '\n';
                            },
                        .approve =
                            [](const std::string &action) {
                                if (!isatty(STDIN_FILENO)) return false;
                                std::cerr << "\n" << action << "\nApprove once? [y/N] ";
                                std::string answer;
                                return std::getline(std::cin, answer) && answer == "y";
                            },
                        .pending = {},
                        .interrupted = [] { return stopped != 0; },
                        .host_tool = {}});
    json params = {{"cwd", std::filesystem::absolute(resolve_target_path(args.target_path)).string()},
                   {"approvalPolicy", "on-request"},
                   {"sandbox", "workspace-write"}};
    if (!args.resume_thread.empty()) params["threadId"] = args.resume_thread;
    if (!args.model_override.empty()) params["model"] = args.model_override;
    auto result = session.open(true, params);
    if (!result) {
        std::cerr << result.error() << '\n';
        return 1;
    }
    std::cerr << "Thread " << (*result)["thread"]["id"] << "\n";
    std::cerr << "Codex · " << text_field(*result, "model", "default")
              << (text_field((*result)["sandbox"], "type") == "readOnly" ? " · read-only" : " · workspace-write")
              << " · /quit to exit\n";
    for (std::string line; std::getline(std::cin, line);) {
        if (line == "/quit" || line == "/exit") break;
        if (line.empty()) continue;
        stopped = 0;
        auto command = workbench::chat_command(line);
        if (command == "/goal" || command == "/goals") {
            auto goal_result = session.goal(line);
            if (!goal_result) {
                std::cerr << goal_result.error() << '\n';
                continue;
            }
            std::cout << workbench::Goals::describe(*goal_result) << '\n';
            if (!goal_result->value("goalPending", false))
                continue;
        }
        if (command == "/help") {
            for (const auto& cmd : workbench::chat_commands)
                std::cout << cmd.name << "  " << cmd.description << '\n';
            continue;
        }
        if (command == "/status") {
            std::cout << text_field(*result, "model", "default") << " · thread "
                      << result->at("thread").at("id") << '\n';
            if (!usage.is_null()) std::cout << usage.dump(2) << '\n';
            continue;
        }
        if (command == "/model") {
            auto models = AppSession::models(true);
            if (!models) std::cerr << models.error() << '\n';
            else for (const auto& model : *models) std::cout << text_field(model, "model") << '\n';
            continue;
        }
        if (command == "/skills") {
            auto skills = session.list_skills();
            if (!skills) std::cerr << skills.error() << '\n';
            else for (const auto& skill : skills->at("skills"))
                std::cout << text_field(skill, "name") << " · " << text_field(skill, "description") << '\n';
            continue;
        }
        if (command == "/fork") {
            auto fork = session.fork_thread();
            if (!fork) std::cerr << fork.error() << '\n';
            else std::cout << "Fork saved. Open with icarus --engine codex --resume "
                           << text_field(*fork, "branch") << '\n';
            continue;
        }
        if (command.empty() && line.starts_with("/")) {
            std::cerr << "Unknown command. Use /help.\n";
            continue;
        }
        auto turn = session.turn(command.empty() ? line : "", command == "/compact", {}, {},
                                 command == "/review");
        while (turn && turn->value("goalPending", false) && !stopped)
            turn = session.turn("");
        std::cout << '\n';
        if (!turn) {
            std::cerr << turn.error() << '\n';
            return 1;
        }
        if (text_field(*turn, "status", "") == "interrupted") continue;
        if (text_field(*turn, "status", "") != "completed") {
            std::cerr << "Codex turn failed: " << (*turn)["error"].dump() << '\n';
            return 1;
        }
    }
    return 0;
}
