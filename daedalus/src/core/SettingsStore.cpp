#include <daedalus/ProviderPlugin.h>
#include <daedalus/ProviderRegistry.h>
#include "core/Logger.h"
#include <workbench/ProviderMetadata.h>
namespace workbench {
// §ProviderPlugins: resolve the plugin for a provider row. The explicit
// `plugin` hint wins; otherwise auto-detect from name/host (resolve()
// always falls back to the OpenAI-compatible default, so this never
// returns nullptr).
static std::shared_ptr<daedalus::ProviderPlugin> plugin_for_row(std::string_view hint,
                                               std::string_view name,
                                               std::string_view host)
{
    if (!hint.empty()) {
        if (auto pl = daedalus::ProviderRegistry::plugin_for_name(hint)) {
            // Compatibility for providers saved before Strata existed: their
            // explicit generic hint must not hide the now-specific plugin.
            // Other generic pins (notably Ollama/loopback) remain authoritative.
            if (hint != "openai-compatible" ||
                daedalus::ProviderRegistry::resolve(name, host)->name() != "strata")
                return pl;
        }
    }
    return daedalus::ProviderRegistry::resolve(name, host);
}

ProviderMetadata provider_metadata(std::string_view hint, std::string_view name, std::string_view host) {
    auto plugin = plugin_for_row(hint,name,host);
    return {plugin->chat_endpoint(),plugin->models_endpoint(),
        [plugin](std::string_view id){return plugin->context_size_for(id);},
        [plugin](std::string_view id){return plugin->supported_thinking_levels(id);}};
}
void settings_warning(const std::string &message) { LOG_WARNING(message); }
}
