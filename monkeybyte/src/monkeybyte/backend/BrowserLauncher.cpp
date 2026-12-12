// SPDX-License-Identifier: BSL-1.0
#include "monkeybyte/backend/BrowserLauncher.h"

#include <giomm/appinfo.h>
#include <glibmm/shell.h>
#include <glibmm/spawn.h>

#include <gio/gio.h>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <utility>

namespace monkeybyte::browser {
namespace {

constexpr const char* host_command_variable = "MONKEYBYTE_HOST_BROWSER_COMMAND";

void finish(const LaunchCallback& callback, bool launched, std::string message) {
    if (callback) callback({launched, std::move(message)});
}

std::string error_message(const GError* error) {
    return error && error->message ? error->message : "unknown desktop error";
}

void fallback_after_portal_error(std::string uri, LaunchCallback callback,
                                 const std::string& portal_error) {
    // Never try the container's own Gio handlers: they are not the user's
    // browser and commonly have no desktop association at all.
    if (detail::running_in_container()) {
        finish(callback, false,
               "The host desktop portal could not open the browser: " + portal_error +
                   ". Configure " + host_command_variable +
                   " with a host launcher (for example, ssh user@host xdg-open), "
                   "or use Copy Authorization URL.");
        return;
    }

    try {
        Gio::AppInfo::launch_default_for_uri(uri);
        finish(callback, true, "Opening in your native desktop browser.");
    } catch (const Glib::Error& error) {
        finish(callback, false,
               "Neither the desktop portal nor the native browser handler worked: " +
                   portal_error + "; " + error.what());
    }
}

struct PortalRequest {
    std::string uri;
    LaunchCallback callback;
};

void portal_request_finished(GObject* source, GAsyncResult* result, gpointer user_data) {
    auto request = std::unique_ptr<PortalRequest>(static_cast<PortalRequest*>(user_data));
    GError* raw_error = nullptr;
    auto response = std::unique_ptr<GVariant, decltype(&g_variant_unref)>(
        g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &raw_error),
        &g_variant_unref);
    auto error = std::unique_ptr<GError, decltype(&g_error_free)>(raw_error, &g_error_free);
    if (!response) {
        fallback_after_portal_error(std::move(request->uri), std::move(request->callback),
                                    error_message(error.get()));
        return;
    }
    finish(request->callback, true,
           "Opening in your host system browser through the desktop portal.");
}

void launch_with_configured_host_command(std::string_view command, const std::string& uri,
                                         LaunchCallback callback) {
    auto arguments = detail::host_command_arguments(command, uri);
    if (!arguments) {
        finish(callback, false, arguments.error());
        return;
    }
    try {
        Glib::spawn_async("", *arguments, Glib::SpawnFlags::SEARCH_PATH);
        finish(callback, true, "Starting your configured host browser command.");
    } catch (const Glib::Error& error) {
        finish(callback, false,
               std::string("The configured host browser command failed: ") + error.what());
    }
}

} // namespace

namespace detail {

bool is_http_uri(std::string_view uri) {
    const auto scheme_end = uri.find("://");
    if (scheme_end == std::string_view::npos) return false;
    const auto scheme = uri.substr(0, scheme_end);
    return (scheme == "https" || scheme == "http") && scheme_end + 3 < uri.size() &&
           uri.find_first_of(" \t\r\n") == std::string_view::npos;
}

bool running_in_container() {
    if (const char* marker = std::getenv("container"); marker && *marker) return true;
    std::error_code ec;
    return std::filesystem::exists("/.dockerenv", ec) ||
           std::filesystem::exists("/run/.containerenv", ec);
}

std::expected<std::vector<std::string>, std::string>
host_command_arguments(std::string_view command, std::string_view uri) {
    if (command.empty()) return std::unexpected("The configured host browser command is empty.");
    try {
        auto arguments = Glib::shell_parse_argv(std::string(command));
        if (arguments.empty())
            return std::unexpected("The configured host browser command is empty.");
        bool substituted = false;
        for (auto& argument : arguments) {
            if (argument == "{uri}") {
                argument = uri;
                substituted = true;
            }
        }
        if (!substituted) arguments.emplace_back(uri);
        return arguments;
    } catch (const Glib::Error& error) {
        return std::unexpected(std::string("Invalid host browser command: ") + error.what());
    }
}

} // namespace detail

void launch_external(std::string uri, LaunchCallback callback) {
    if (!detail::is_http_uri(uri)) {
        finish(callback, false, "Only valid HTTP and HTTPS browser URLs are allowed.");
        return;
    }
    if (const char* command = std::getenv(host_command_variable); command && *command) {
        launch_with_configured_host_command(command, uri, std::move(callback));
        return;
    }

    GError* raw_error = nullptr;
    auto connection = std::unique_ptr<GDBusConnection, decltype(&g_object_unref)>(
        g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &raw_error), &g_object_unref);
    auto error = std::unique_ptr<GError, decltype(&g_error_free)>(raw_error, &g_error_free);
    if (!connection) {
        fallback_after_portal_error(std::move(uri), std::move(callback),
                                    error_message(error.get()));
        return;
    }

    auto request = std::make_unique<PortalRequest>(PortalRequest{std::move(uri), std::move(callback)});
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    // Build every argument that dereferences request BEFORE releasing it.
    // Function-argument evaluation order is unspecified; releasing in the
    // g_dbus_connection_call argument list otherwise allowed a null c_str().
    auto* parameters = g_variant_new("(ssa{sv})", "", request->uri.c_str(), &options);
    auto* request_data = request.release();
    g_dbus_connection_call(connection.get(), "org.freedesktop.portal.Desktop",
                           "/org/freedesktop/portal/desktop", "org.freedesktop.portal.OpenURI",
                           "OpenURI", parameters, G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE,
                           10000, nullptr, portal_request_finished, request_data);
}

} // namespace monkeybyte::browser
