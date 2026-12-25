#pragma once

#include <filesystem>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace monkeybyte::media {

enum class Kind { Image, Audio, Video, Svg, Pdf };
struct File {
    std::filesystem::path path;
    Kind kind;
    bool sandbox_uri = false;
};
struct Reference {
    size_t begin, end;
    std::string caption;
    File file;
    bool duplicate;
};
using Seen = std::unordered_set<std::string>;

std::optional<File> resolve(const std::filesystem::path& workspace, const std::string& path);
bool valid(const std::filesystem::path& workspace, const File& file);
std::vector<Reference> references(const std::filesystem::path& workspace,
                                  const std::string& markdown, Seen& seen);
nlohmann::json definition();
std::string presentation(const std::filesystem::path& workspace, const nlohmann::json& args);
// Called on the session/history worker before reducing a tool result to text.
std::string completed(const std::filesystem::path& workspace, const nlohmann::json& item,
                      bool show_viewed);
bool carries_media(const nlohmann::json& item);

} // namespace monkeybyte::media
