#include "monkeybyte/ui/WindowScreenshot.h"

#include <gtk/gtk.h>

namespace monkeybyte {

std::expected<WindowScreenshot, std::string> capture_widget_screenshot(
    Gtk::Widget& widget, const std::string& path) {
    const int width = widget.get_width();
    const int height = widget.get_height();
    if (width <= 0 || height <= 0)
        return std::unexpected<std::string>("widget not realized");

    // GTK4 has no public gtk_widget_snapshot() for an arbitrary root. Build
    // a fresh render-node tree by asking that root to snapshot each direct
    // child. snapshot_child() applies the child's transform and visibility
    // before invoking its normal GTK snapshot implementation.
    //
    // VTE needs no special screenshot API: its GtkWidget snapshot draws the
    // terminal cells, scrollback and cursor into this same node tree. This
    // captures the actual VTE contents rather than reading its text or
    // copying the X11/Wayland window. Do not replace this with
    // GtkWidgetPaintable: its cached contents can be empty, which made
    // app.screenshot intermittently fail with "no render node".
    auto* root = GTK_WIDGET(widget.gobj());
    auto* snapshot = gtk_snapshot_new();
    for (auto* child = gtk_widget_get_first_child(root); child;
         child = gtk_widget_get_next_sibling(child))
        gtk_widget_snapshot_child(root, child, snapshot);

    // Ownership of the snapshot transfers to the returned render node. A
    // widget which has not drawn yet can legitimately produce no node.
    auto* node = gtk_snapshot_free_to_node(snapshot);
    if (!node)
        return std::unexpected<std::string>("widget produced no render node");

    // A non-native terminal page still renders through its containing
    // window's renderer; gtk_widget_get_native() locates that window.
    auto* native = gtk_widget_get_native(root);
    auto* renderer = native ? gtk_native_get_renderer(native) : nullptr;
    if (!renderer) {
        gsk_render_node_unref(node);
        return std::unexpected<std::string>("widget renderer unavailable");
    }

    // Render the fresh nodes through the native window's own GSK renderer.
    // This preserves the same GTK/VTE drawing path used on screen while
    // producing an in-memory texture which needs no compositor access.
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

std::expected<WindowScreenshot, std::string> capture_window_screenshot(
    Gtk::Window& window, const std::string& path) {
    return capture_widget_screenshot(window, path);
}

} // namespace monkeybyte
