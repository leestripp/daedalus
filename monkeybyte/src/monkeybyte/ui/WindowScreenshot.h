#pragma once

#include <gtkmm/widget.h>
#include <gtkmm/window.h>

#include <expected>
#include <string>

namespace monkeybyte {

struct WindowScreenshot {
    int width = 0;
    int height = 0;
};

// Capture a widget's current child tree, including any VTE terminal, to a
// PNG. Unlike GtkWidgetPaintable, this does not depend on a previously
// cached frame being available.
std::expected<WindowScreenshot, std::string> capture_widget_screenshot(
    Gtk::Widget& widget, const std::string& path);

// Whole-window convenience wrapper used by app.screenshot.
std::expected<WindowScreenshot, std::string> capture_window_screenshot(
    Gtk::Window& window, const std::string& path);

} // namespace monkeybyte
