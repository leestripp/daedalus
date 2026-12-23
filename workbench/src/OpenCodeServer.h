// SPDX-License-Identifier: BSL-1.0
#pragma once
#include "DesktopMcp.h"
#include <deque>
#include <mutex>

namespace workbench {
class OpenCodeServer {
    using Json = AppSession::Json;
    using Result = AppSession::Result;
    AppSession::Callbacks &cb;
    DesktopMcp &desktop;
    pid_t pid = -1;
    int output = -1;
    std::string origin, auth, base;
    bool active = false;
    long long seq = 0;
    Result request(const std::string &path, const Json &body = nullptr);
    Result history(bool replay);

  public:
    OpenCodeServer(AppSession::Callbacks &callbacks, DesktopMcp &bridge) : cb(callbacks), desktop(bridge) {}
    ~OpenCodeServer();
    Result start(const std::string &cwd, const std::string &relay);
    Result catalog();
    Result open(const Json &params);
    Result turn(const std::string &text, std::mutex &mutex, bool &cancel, std::deque<std::string> &steers,
                bool &accepting);
};
} // namespace workbench
