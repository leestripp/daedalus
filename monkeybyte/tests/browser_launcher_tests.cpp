// Integration contract for the real asynchronous OpenURI portal path.
// Uses a private GTestDBus and a fake host portal: no browser is launched.

#include "monkeybyte/backend/BrowserLauncher.h"

#include <giomm/init.h>
#include <glibmm/init.h>

#include <gio/gio.h>
#include <gio/gtestdbus.h>

#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>

namespace {

int failures = 0;

void check(bool condition, const std::string& description) {
    if (condition) {
        std::cout << "  ok: " << description << '\n';
    } else {
        std::cerr << "FAIL: " << description << '\n';
        ++failures;
    }
}

} // namespace

int main() {
    auto* test_bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(test_bus);
    const char* address = g_test_dbus_get_bus_address(test_bus);
    if (!address) {
        std::cerr << "FAIL: private test bus did not start\n";
        g_object_unref(test_bus);
        return EXIT_FAILURE;
    }
    ::setenv("DBUS_SESSION_BUS_ADDRESS", address, 1);
    ::unsetenv("MONKEYBYTE_HOST_BROWSER_COMMAND");
    Glib::init();
    Gio::init();

    GError* error = nullptr;
    auto* connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (!connection) {
        std::cerr << "FAIL: private bus connection: " << error->message << '\n';
        g_error_free(error);
        g_test_dbus_down(test_bus);
        g_object_unref(test_bus);
        return EXIT_FAILURE;
    }

    const auto* interface_xml = R"xml(
      <node>
        <interface name="org.freedesktop.portal.OpenURI">
          <method name="OpenURI">
            <arg type="s" name="parent_window" direction="in"/>
            <arg type="s" name="uri" direction="in"/>
            <arg type="a{sv}" name="options" direction="in"/>
            <arg type="o" name="handle" direction="out"/>
          </method>
        </interface>
      </node>)xml";
    auto* node = g_dbus_node_info_new_for_xml(interface_xml, &error);
    check(node != nullptr, "fake portal interface parses");

    GDBusInterfaceVTable vtable{};
    vtable.method_call = [](GDBusConnection*, const gchar*, const gchar*, const gchar*,
                            const gchar* method, GVariant* parameters,
                            GDBusMethodInvocation* invocation, gpointer user_data) {
        if (std::string_view(method) != "OpenURI") {
            g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
                                                  G_DBUS_ERROR_UNKNOWN_METHOD,
                                                  "unexpected method");
            return;
        }
        const gchar* uri = nullptr;
        g_variant_get_child(parameters, 1, "&s", &uri);
        auto* output = static_cast<std::pair<std::string, int>*>(user_data);
        output->first = uri ? uri : "";
        ++output->second;
        g_dbus_method_invocation_return_value(
            invocation, g_variant_new("(o)", "/org/freedesktop/portal/desktop/request/test/1"));
    };
    auto callback_data = std::pair<std::string, int>{};
    const guint registration = g_dbus_connection_register_object(
        connection, "/org/freedesktop/portal/desktop", node->interfaces[0], &vtable,
        &callback_data, nullptr, &error);
    check(registration != 0, "fake portal object registers");
    const guint owner = g_bus_own_name_on_connection(
        connection, "org.freedesktop.portal.Desktop", G_BUS_NAME_OWNER_FLAGS_NONE,
        nullptr, nullptr, nullptr, nullptr);

    auto* loop = g_main_loop_new(nullptr, FALSE);
    bool callback_received = false;
    bool launched = false;
    std::string result_message;
    auto timeout_state = std::pair<GMainLoop*, bool>{loop, false};
    const guint stable_timeout = g_timeout_add(5000, [](gpointer user_data) -> gboolean {
        auto* state = static_cast<std::pair<GMainLoop*, bool>*>(user_data);
        state->second = true;
        g_main_loop_quit(state->first);
        return G_SOURCE_REMOVE;
    }, &timeout_state);

    const std::string expected_uri = "https://auth.example.test/authorize?a=1&b=two";
    monkeybyte::browser::launch_external(expected_uri,
        [&](const monkeybyte::browser::LaunchResult& result) {
            callback_received = true;
            launched = result.launched;
            result_message = result.message;
            g_main_loop_quit(loop);
        });
    g_main_loop_run(loop);
    if (!timeout_state.second) g_source_remove(stable_timeout);

    check(callback_received, "real asynchronous portal callback completes");
    check(launched, "portal request reports success: " + result_message);
    check(!timeout_state.second, "portal response avoids timeout");
    check(callback_data.second == 1, "fake host portal receives exactly one request");
    check(callback_data.first == expected_uri, "complete authorization URI reaches host portal unchanged");

    g_bus_unown_name(owner);
    if (registration) g_dbus_connection_unregister_object(connection, registration);
    if (node) g_dbus_node_info_unref(node);
    if (error) g_error_free(error);
    g_main_loop_unref(loop);
    g_object_unref(connection);
    g_test_dbus_down(test_bus);
    g_object_unref(test_bus);

    std::cout << (failures == 0 ? "ALL BROWSER LAUNCHER TESTS PASSED\n"
                                : std::to_string(failures) + " FAILURES\n");
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
