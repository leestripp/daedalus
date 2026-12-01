#pragma once

#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include <nlohmann/json.hpp>

namespace monkeybyte::tool_result {

// Tool contracts are not uniform: some failures carry success=false or an
// error key, while execute_bash uses status=error plus exit/signal details.
// Keep card presentation faithful to all of those forms in one place.
[[nodiscard]] inline bool succeeded(const nlohmann::json& result) {
    if (result.contains("error") || !result.value("success", true)) return false;
    const std::string status = result.value("status", "");
    if (status == "error" || status == "cancelled" || status == "denied")
        return false;
    if (result.value("signaled", false)) return false;
    if (const auto code = result.find("exit_code");
        code != result.end() && code->is_number() && code->get<int>() != 0) {
        return false;
    }
    return true;
}

// Correlates a background process ID with the original model tool-call ID.
// take_call_id is one-shot: a late/duplicate completion cannot finish a card
// twice or accidentally target a different tool invocation.
class BackgroundCallRegistry {
public:
    void add(std::string process_id, std::string call_id) {
        std::lock_guard lock(mutex_);
        calls_[std::move(process_id)] = std::move(call_id);
    }

    [[nodiscard]] std::optional<std::string> take_call_id(
        std::string_view process_id) {
        std::lock_guard lock(mutex_);
        const auto it = calls_.find(std::string(process_id));
        if (it == calls_.end()) return std::nullopt;
        std::string call_id = std::move(it->second);
        calls_.erase(it);
        return call_id;
    }

private:
    std::mutex mutex_;
    std::unordered_map<std::string, std::string> calls_;
};

} // namespace monkeybyte::tool_result
