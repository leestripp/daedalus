#pragma once
#include <nlohmann/json.hpp>

namespace workbench {
// Host-facing services without creating an Agent or project FileIO.
nlohmann::json brain_definition();
nlohmann::json run_brain(const nlohmann::json &args);
nlohmann::json search_definition();
nlohmann::json run_search(const nlohmann::json &args);
} // namespace workbench
