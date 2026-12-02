#pragma once

#include <string>
#include <string_view>

#ifndef MONKEYBYTE_VERSION
#define MONKEYBYTE_VERSION "dev"
#endif

namespace monkeybyte {

inline bool is_version_flag(std::string_view arg) {
    return arg == "-V" || arg == "--version";
}

inline std::string app_title(std::string_view workspace_name = {}) {
    std::string title = "MonkeyByte ";
    title += MONKEYBYTE_VERSION;
    if (!workspace_name.empty()) {
        title += " — ";
        title += workspace_name;
    }
    return title;
}

} // namespace monkeybyte
