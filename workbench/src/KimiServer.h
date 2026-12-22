#pragma once
#include "DesktopMcp.h"
#include <deque>
#include <mutex>
#include <sys/types.h>

namespace workbench {
// One KAP process and one workspace binding per AppSession.
class KimiServer {
    using Json = AppSession::Json;
    using Result = AppSession::Result;
    AppSession::Callbacks &cb;
    DesktopMcp &desktop;
    pid_t pid = -1;
    int output = -1;
    std::filesystem::path home;
    std::string origin, token, session, base;
    bool running = false;
    long long goal_cursor = -1;
    Result request(const std::string &path, const Json &body = nullptr);
    void report_limits();
    Result turns(long long after);
    Result answer(const Json &interaction);

  public:
    KimiServer(AppSession::Callbacks &callbacks, DesktopMcp &mcp) : cb(callbacks), desktop(mcp) {}
    ~KimiServer();
    Result start(const std::string &command, const std::string &relay = {});
    Result catalog();
    Result skills() { return request(base + "/skills"); }
    Result fork_session() { return request(base + ":fork", Json::object()); }
    Json limits();
    Result open(const Json &params);
    Result goal(const std::string& action = {}, const Json& desired = nullptr);
    Result compact(std::mutex &mutex, bool &cancel);
    Result turn(const Json &input, std::mutex &mutex, bool &cancel, std::deque<std::string> &steers);
};
} // namespace workbench
