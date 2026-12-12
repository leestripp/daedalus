#pragma once

#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace monkeybyte::browser {

struct LaunchResult {
    bool launched = false;
    std::string message;
};

using LaunchCallback = std::function<void(LaunchResult)>;

// Ask the desktop's OpenURI portal to launch the user's default browser. The
// portal is host-side when the session bus is shared into a container. Native
// desktops fall back to Gio; containers never fall back to a container browser.
void launch_external(std::string uri, LaunchCallback callback);

namespace detail {

bool is_http_uri(std::string_view uri);
bool running_in_container();
std::expected<std::vector<std::string>, std::string>
host_command_arguments(std::string_view command, std::string_view uri);

} // namespace detail
} // namespace monkeybyte::browser
