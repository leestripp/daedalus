#include "daedalus/approval.h"

#include "tools/ToolHandler.h"

namespace daedalus {

bool request_bash_command_approval(std::string_view command) {
    const std::string owned(command);
    if (!ToolHandler::request_command_approval(owned)) return false;
    if (ToolHandler::remember_approvals_enabled())
        ToolHandler::add_session_approved_command_internal(owned);
    return true;
}

} // namespace daedalus
