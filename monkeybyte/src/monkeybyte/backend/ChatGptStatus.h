// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace daedalus {
class SettingsStore;
}

namespace monkeybyte::chatgpt {

// Connection text is derived from the persisted account/token files, never
// reset to a signed-out default when the settings panel is reconstructed.
std::string restored_connection_summary(daedalus::SettingsStore& store);
std::size_t saved_model_count(const daedalus::SettingsStore& store,
                              std::string_view provider = {});

} // namespace monkeybyte::chatgpt
