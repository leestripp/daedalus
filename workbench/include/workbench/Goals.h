#pragma once
#include <expected>
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>

namespace workbench {
// Owner-thread only. External engines own their live objective. Only the
// native driver restores a live record from this file, always paused.
class Goals {
  public:
    using Json = nlohmann::json;
    using Result = std::expected<Json, std::string>;
    using Apply = std::function<Result(const std::string&, const Json&)>;
    explicit Goals(std::filesystem::path file, bool native = false);
    Result command(std::string line, const Apply& apply = {});
    Result observe(Json goal);
    const Json& current() const { return state_.at("goal"); }
    bool active() const;
    bool advance() const;
    static std::string describe(const Json&);

  private:
    Result save(Json state);
    std::filesystem::path file_;
    Json state_ = {{"goal", nullptr}, {"queue", Json::array()}, {"history", Json::array()}};
    std::string error_;
};
} // namespace workbench
