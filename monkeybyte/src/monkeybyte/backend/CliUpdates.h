#pragma once
#include <functional>
#include <string>
#include <vector>

namespace monkeybyte::updates {

struct Tool {
    std::string id, label, path, installed, latest, message;
    bool available() const;
};

bool fresh_cache(const std::string& cache);
bool newer(const std::string& latest, const std::string& installed);
// Blocking operations. Pass only version metadata across the cache boundary.
std::vector<Tool> check(const std::string& cache);
std::string cache_versions(const std::vector<Tool>& tools);
bool update(Tool& tool, const std::function<void()>& verifying = {});
Tool package(const std::string& id);
bool can_remove(const Tool& tool);
void change_installation(Tool& tool);

} // namespace monkeybyte::updates
