#pragma once
#include <functional>
#include <string>
#include <vector>
#include <workbench/types/ThinkingLevel.h>
namespace workbench {
struct ProviderMetadata {
    std::string chat, models;
    std::function<size_t(std::string_view)> context_size;
    std::function<std::vector<ThinkingLevel>(std::string_view)> levels;
};
ProviderMetadata provider_metadata(std::string_view hint, std::string_view name, std::string_view host);
void settings_warning(const std::string &message);
} // namespace workbench
