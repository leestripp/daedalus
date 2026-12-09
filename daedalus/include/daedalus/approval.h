#pragma once

#include <string_view>

namespace daedalus {

/// Apply the same command-approval policy as execute_bash: auto-approve,
/// session/persisted approval caches, then the host approval handler. On
/// success, record the session approval when remember-approvals is enabled.
[[nodiscard]] bool request_bash_command_approval(std::string_view command);

} // namespace daedalus
