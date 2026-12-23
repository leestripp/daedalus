#pragma once
#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <string_view>

namespace workbench {
enum class Protocol { Icarus, Codex, Kap, OpenCode };
struct CliAgent {
    const char *id, *label, *command, *argument, *hint;
    Protocol protocol;
};
inline constexpr std::array cli_agents{
    CliAgent{"icarus", "Icarus", "icarus", "app-server", "Configure local models below", Protocol::Icarus},
    CliAgent{"codex", "Codex", "codex", "app-server", "Sign in with codex login", Protocol::Codex},
    CliAgent{"kimi", "Kimi Code", "kimi", "web", "Sign in with kimi login", Protocol::Kap},
    CliAgent{"opencode", "OpenCode", "opencode", "serve", "Native server · choose a provider or a free model", Protocol::OpenCode}};
inline const CliAgent *cli_agent(std::string_view id) {
    for (const auto &driver : cli_agents)
        if (id == driver.id)
            return &driver;
    return nullptr;
}

// Icarus opts into this view once before launching workers. Other consumers
// retain the complete provider registry.
void use_local_provider_catalog();
bool local_provider_catalog();

// Preserve legacy records for other Daedalus consumers and rollback.
inline bool icarus_provider(std::string name, std::string host, std::string plugin) {
    for (auto *s : {&name, &host, &plugin})
        std::ranges::transform(*s, s->begin(), [](unsigned char c) { return std::tolower(c); });
    return plugin != "moonshot" && plugin != "minimax" && plugin != "openai" && !name.starts_with("kimi") &&
           !name.starts_with("moonshot") && !name.starts_with("minimax") && name != "openai" &&
           host.find("api.kimi.") == std::string::npos && host.find("moonshot.") == std::string::npos &&
           host.find("api.openai.com") == std::string::npos &&
           host.find("api.minimax.") == std::string::npos;
}
} // namespace workbench
