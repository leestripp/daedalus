#pragma once
#include <poll.h>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace monkeybyte {
// Headless MCP stdio transport. Never initialize GTK, settings or a second agent.
inline int desktop_relay(std::string_view path) {
    sockaddr_un addr{};
    if (!path.starts_with("/tmp/monkeybyte-mcp-") || !path.ends_with("/rpc") ||
        path.size() >= sizeof(addr.sun_path))
        return 1;
    addr.sun_family = AF_UNIX;
    path.copy(addr.sun_path, path.size());
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)))
        return 1;
    pollfd sources[] = {{0, POLLIN, 0}, {fd, POLLIN, 0}};
    while (poll(sources, 2, -1) > 0) {
        for (auto &src : sources) {
            if (!src.revents)
                continue;
            char bytes[16384];
            auto n = read(src.fd, bytes, sizeof(bytes));
            if (n <= 0)
                return 0;
            for (ssize_t i = 0; i < n;) {
                auto sent = write(src.fd == fd ? 1 : fd, bytes + i, n - i);
                if (sent <= 0)
                    return 1;
                i += sent;
            }
        }
    }
    return 0;
}
} // namespace monkeybyte
