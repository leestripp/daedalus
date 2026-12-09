#include "monkeybyte/ui/WindowScreenshot.h"

#include <gtk/gtk.h>

namespace monkeybyte {

std::expected<WindowScreenshot, std::string> capture_window_screenshot(
    Gtk::Window& window, const std::string& path) {
    const int width = window.get_width();
    const int height = window.get_height();
    if (width <= 0 || height <= 0)
        return std::unexpected<std::string>("window not realized");

    // GTK4 has no public gtk_widget_snapshot() for a root window. Instead,
    // build a fresh render-node tree by asking the native GtkWindow to
    // snapshot each of its direct children. snapshot_child() applies the
    // child's transform and visibility before invoking its normal GTK
    // snapshot implementation.
    //
    // VTE needs no special screenshot API: its GtkWidget snapshot draws the
    // terminal cells, scrollback and cursor into this same node tree. This
    // captures the actual VTE contents rather than reading its text or
    // copying the X11/Wayland window.
    auto* widget = GTK_WIDGET(window.gobj());
    auto* snapshot = gtk_snapshot_new();
    for (auto* child = gtk_widget_get_first_child(widget); child;
         child = gtk_widget_get_next_sibling(child))
        gtk_widget_snapshot_child(widget, child, snapshot);

    // Ownership of the snapshot transfers to the returned render node. A
    // window which has not drawn yet can legitimately produce no node; do
    // not substitute GtkWidgetPaintable here, because its cached contents
    // can also be empty and made app.screenshot intermittently fail.
    auto* node = gtk_snapshot_free_to_node(snapshot);
    if (!node)
        return std::unexpected<std::string>("window produced no render node");

    auto* renderer = gtk_native_get_renderer(GTK_NATIVE(window.gobj()));
    if (!renderer) {
        gsk_render_node_unref(node);
        return std::unexpected<std::string>("window renderer unavailable");
    }

    // Render the fresh nodes through the window's own GSK renderer. This
    // preserves the same GTK/VTE drawing path used on screen while producing
    // an in-memory texture which can be saved without compositor access.
    const graphene_rect_t bounds =
        GRAPHENE_RECT_INIT(0, 0, static_cast<float>(width),
                           static_cast<float>(height));
    auto* texture = gsk_renderer_render_texture(renderer, node, &bounds);
    gsk_render_node_unref(node);
    if (!texture)
        return std::unexpected<std::string>("render to texture failed");

    const bool saved = gdk_texture_save_to_png(texture, path.c_str());
    g_object_unref(texture);
    if (!saved)
        return std::unexpected<std::string>("could not write " + path);
    return WindowScreenshot{width, height};
}

} // namespace monkeybyte
