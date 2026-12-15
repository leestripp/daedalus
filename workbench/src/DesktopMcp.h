#pragma once
#include <filesystem>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <workbench/AppSession.h>

namespace workbench {
// §CLI 2026-12-15. One private endpoint per child. Service calls on the
// existing turn worker so GTK cancellation and approval lifetimes stay intact.
class DesktopMcp {
    using Json = AppSession::Json;
    int listener = -1;
    struct Connection {
        int fd = -1;
        std::string pending;
        void disconnect() {
            if (fd >= 0)
                close(fd);
            fd = -1;
            pending.clear();
        }
        ~Connection() { disconnect(); }
    };
    // Codex can open separate connections for discovery and execution.
    Connection peers[4];
    std::string dir;
    Json catalog = Json::array();

    Json dispatch(const Json &frame, const AppSession::Callbacks &cb, bool active) {
        auto method = frame.value("method", "");
        if (method == "initialize")
            return {{"protocolVersion", "2025-06-18"},
                    {"capabilities", {{"tools", Json::object()}}},
                    {"serverInfo", {{"name", "monkeybyte"}, {"version", "2"}}}};
        if (method == "resources/list")
            return {{"resources", Json::array()}};
        if (method == "resources/templates/list")
            return {{"resourceTemplates", Json::array()}};
        if (method == "ping")
            return Json::object();
        if (method == "tools/list")
            return {{"tools", catalog}};
        if (method != "tools/call")
            return nullptr;
        const auto &params = frame.at("params");
        auto name = params.value("name", "");
        auto args = params.value("arguments", Json::object());
        Json result = {{"error", "Desktop operation unavailable"}};
        for (const auto &tool : catalog) {
            if (tool.at("name") != name || !active || !args.is_object() || !cb.host_tool)
                continue;
            try {
                result = cb.host_tool(name, args);
            } catch (const std::exception&) {
                result = {{"error", "Invalid arguments or failed operation"}, {"code", "invalid_request"}};
            }
            break;
        }
        if (result.contains("png_base64") && !result.contains("error"))
            return {{"content", Json::array({{{"type", "image"},
                                              {"mimeType", "image/png"},
                                              {"data", result.at("png_base64")}}})},
                    {"isError", false}};
        bool failed = result.contains("error") || result.value("status", "") == "error";
        if (failed) {
            result["status"] = "error";
            if (!result.contains("error"))
                result["error"] = result.value("message", "Operation failed");
            if (!result.contains("code"))
                result["code"] = "operation_failed";
        } else if (!result.contains("status") && name != "workspace_info")
            result["status"] = "ok";
        auto text = result.dump(-1, ' ', false, Json::error_handler_t::replace);
        if (text.size() > 4000000) {
            failed = true;
            result = {{"error", "Request fewer results"}, {"code", "result_too_large"}};
            text = result.dump();
        }
        return {{"content", Json::array({{{"type", "text"}, {"text", text}}})}, {"isError", failed}};
    }

  public:
    std::string path;
    ~DesktopMcp() {
        if (listener >= 0)
            close(listener);
        if (!path.empty())
            unlink(path.c_str());
        if (!dir.empty())
            rmdir(dir.c_str());
    }
    bool start(const Json &tools) {
        for (const auto &def : tools) {
            auto &f = def.at("function");
            catalog.push_back({{"name", f.at("name")},
                               {"description", f.at("description")},
                               {"inputSchema", f.at("parameters")}});
        }
        char tmp[] = "/tmp/monkeybyte-mcp-XXXXXX";
        if (!mkdtemp(tmp))
            return false;
        dir = tmp;
        path = dir + "/rpc";
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        path.copy(addr.sun_path, sizeof(addr.sun_path) - 1);
        listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        return listener >= 0 && !bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) &&
               !listen(listener, 4);
    }
    void pump(const AppSession::Callbacks &cb, bool active) {
        if (listener < 0)
            return;
        for (auto &connection : peers) {
            if (connection.fd < 0)
                connection.fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
            if (connection.fd >= 0)
                service(connection, cb, active);
        }
    }

  private:
    void service(Connection &connection, const AppSession::Callbacks &cb, bool active) {
        int peer = connection.fd;
        auto &pending = connection.pending;
        char data[65536];
        auto n = recv(peer, data, sizeof(data), MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        if (n <= 0 || pending.size() + n > 2000000)
            return connection.disconnect();
        pending.append(data, n);
        for (;;) {
            auto end = pending.find('\n');
            if (end == std::string::npos)
                return;
            auto msg = Json::parse(pending.begin(), pending.begin() + end, nullptr, false);
            pending.erase(0, end + 1);
            if (!msg.is_object() || !msg.contains("id"))
                continue;
            Json reply = {{"jsonrpc", "2.0"}, {"id", msg["id"]}};
            Json result;
            try {
                result = dispatch(msg, cb, active);
            } catch (const std::exception &) {
            }
            if (result.is_null())
                reply["error"] = {{"code", -32601}, {"message", "Unsupported desktop request"}};
            else
                reply["result"] = std::move(result);
            auto line = reply.dump() + "\n";
            for (size_t i = 0; i < line.size();) {
                auto written = send(peer, line.data() + i, line.size() - i, MSG_DONTWAIT | MSG_NOSIGNAL);
                if (written < 0 && errno == EAGAIN) {
                    pollfd out{peer, POLLOUT, 0};
                    if (poll(&out, 1, 1000) > 0)
                        continue;
                }
                if (written <= 0)
                    return connection.disconnect();
                i += written;
            }
        }
    }
};
} // namespace workbench
