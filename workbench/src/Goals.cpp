#include <workbench/Goals.h>
#include <algorithm>
#include <charconv>
#include <fstream>
#include <sstream>
#include <unistd.h>
#include <fcntl.h>

namespace workbench {
namespace {
using Json = Goals::Json;
std::string trim(const std::string& s) {
    auto i = s.find_first_not_of(" \t\r\n");
    return i == std::string::npos ? "" : s.substr(i, s.find_last_not_of(" \t\r\n") - i + 1);
}
std::string word(std::string& s) {
    auto i = s.find_first_of(" \t\r\n");
    auto first = s.substr(0, i);
    s = i == s.npos ? "" : trim(s.substr(i));
    return first;
}
long long number(const std::string& s) {
    long long value{};
    auto end = s.data() + s.size();
    auto [p, ec] = std::from_chars(s.data(), end, value);
    return ec == std::errc{} && p == end && value > 0 && value <= 1000000000000LL ? value : -1;
}
bool valid(const Json& g) {
    for (auto key :
         {"stalledTurns", "turnsUsed", "tokensUsed", "timeUsedSeconds", "turnLimit", "tokenBudget", "timeBudget"}) {
        if (g.contains(key) && !g[key].is_null() &&
            (!g[key].is_number_integer() || g[key] < 0 || g[key] > INT64_MAX))
            return false;
    }
    if (g.contains("note") && !g["note"].is_string())
        return false;
    return g.is_object() && g.contains("objective") && g["objective"].is_string() && g.contains("status") &&
           g["status"].is_string();
}
void archive(Json& state, std::string status) {
    auto old = state["goal"];
    if (!valid(old))
        return;
    if (old["status"] != "complete")
        old["status"] = status;
    auto& h = state["history"];
    h.insert(h.begin(), old);
    if (h.size() > 100)
        h.erase(h.end() - 1);
}
} // namespace
Goals::Goals(std::filesystem::path file, bool native) : file_(std::move(file)) {
    std::error_code ec;
    if (!std::filesystem::exists(file_, ec) && !ec)
        return;
    std::ifstream in(file_);
    auto s = Json::parse(in, nullptr, false);
    if (!s.is_object() || !s.contains("goal") || (!s["goal"].is_null() && !valid(s["goal"])) ||
        !s["queue"].is_array() || !s["history"].is_array() ||
        !std::ranges::all_of(s["queue"], [](const Json& j) { return j.is_string(); }) ||
        !std::ranges::all_of(s["history"], valid)) {
        error_ = "Cannot read goal state. Original file preserved.";
        return;
    }
    state_ = std::move(s);
    if (native && valid(current())) {
        for (auto key :
             {"stalledTurns", "turnLimit", "turnsUsed", "tokensUsed", "timeUsedSeconds", "tokenBudget", "timeBudget"})
            if (current().contains(key) && current()[key].is_null())
                state_["goal"].erase(key);
    }
    if (native && active()) {
        state_["goal"]["status"] = "paused";
        if (!current().contains("note"))
            state_["goal"]["note"] = "Session reopened. Resume explicitly.";
    }
}
Goals::Result Goals::save(Json s) {
    if (!error_.empty())
        return std::unexpected(error_);
    if (state_ == s)
        return state_;
    std::error_code ec;
    std::filesystem::create_directories(file_.parent_path(), ec);
    auto tmp = file_.string() + ".XXXXXX";
    auto data = s.dump(-1, ' ', false, Json::error_handler_t::replace);
    int fd = ec ? -1 : mkstemp(tmp.data());
    if (fd < 0)
        return std::unexpected("Cannot create goal state");
    bool ok = write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size()) && fsync(fd) == 0;
    if (close(fd) || !ok || rename(tmp.c_str(), file_.c_str())) {
        unlink(tmp.c_str());
        return std::unexpected("Cannot save goal state");
    }
    state_ = std::move(s);
    return state_;
}
bool Goals::active() const { return valid(current()) && current()["status"] == "active"; }
bool Goals::advance() const {
    return valid(current()) && current()["status"] == "complete" && !state_["queue"].empty();
}
Goals::Result Goals::observe(Json goal) {
    if (!goal.is_null() && !valid(goal))
        return std::unexpected("Invalid goal response");
    auto s = state_;
    if (valid(current()) && (goal.is_null() || current()["objective"] != goal["objective"]))
        archive(s, goal.is_null() ? "cleared" : "replaced");
    s["goal"] = std::move(goal);
    return save(std::move(s));
}
Goals::Result Goals::command(std::string line, const Apply& apply) {
    if (!error_.empty())
        return std::unexpected(error_);
    line = trim(line);
    auto op = word(line);
    if (op == "/goal" || op == "/goals")
        op = word(line);
    if (op.empty() || op == "status" || op == "list" || op == "history")
        return state_;
    auto s = state_;
    auto& q = s["queue"];
    auto& g = s["goal"];
    if (op == "remove" || op == "move" || op == "change" || op == "reuse") {
        auto& items = op == "reuse" ? s["history"] : q;
        auto index = number(word(line));
        if (index < 1 || index > static_cast<long long>(items.size()))
            return std::unexpected("Choose a valid row number");
        auto i = static_cast<size_t>(index - 1);
        if (op == "reuse") {
            line = items[i]["objective"];
            op = "next";
        } else {
            if (op == "change") {
                if (line.empty() || line.size() > 65536)
                    return std::unexpected("Invalid objective");
                q[i] = line;
            } else if (op == "move") {
                auto dest = number(line);
                if (dest < 1 || dest > static_cast<long long>(q.size()))
                    return std::unexpected("Invalid destination");
                auto item = q[i];
                q.erase(q.begin() + i);
                q.insert(q.begin() + (dest - 1), item);
            } else
                q.erase(q.begin() + i);
            return save(std::move(s));
        }
    }
    if (!line.empty() &&
        (op == "pause" || op == "resume" || op == "clear" || op == "cancel" || op == "start"))
        return std::unexpected("Unexpected arguments. Use /goal create followed by the objective.");
    Json limits = Json::object();
    std::string references;
    if (op == "create" || op == "replace") {
        while (line.starts_with("--")) {
            auto flag = word(line);
            if (flag == "--")
                break;
            if (flag == "--image") {
                auto path = word(line);
                if (path.empty() || path.starts_with("--"))
                    return std::unexpected("Expected an image path or URL");
                const bool remote = path.starts_with("https://") || path.starts_with("http://");
                references += remote ? "\nReferenced image URL: " : "\nInspect with read_image: ";
                references += path;
                continue;
            }
            if (flag != "--tokens" && flag != "--turns" && flag != "--seconds")
                return std::unexpected("Expected --tokens, --turns or --seconds and a positive number");
            auto amount = number(word(line));
            if (amount < 1)
                return std::unexpected("Invalid goal limit");
            limits[flag == "--tokens"  ? "tokenBudget"
                   : flag == "--turns" ? "turnLimit"
                                       : "timeBudget"] = amount;
        }
    }
    if (op == "start") {
        if (q.empty())
            return std::unexpected("No queued goals");
        line = q.front();
        q.erase(q.begin());
        op = "create";
    }
    if (op != "pause" && op != "resume" && op != "clear" && op != "cancel" && op != "budget" &&
        op != "limit" && op != "time") {
        if (op != "create" && op != "replace" && op != "next" && op != "edit") {
            line = trim(op + " " + line);
            op = "create";
        }
        if (!line.empty())
            line += references;
        if (line.empty() || line.size() > 65536)
            return std::unexpected("Enter an objective (1–65536 bytes)");
        if (op == "next") {
            if (q.size() >= 100)
                return std::unexpected("Queue full");
            q.push_back(line);
            return save(std::move(s));
        }
    }
    if (op == "create" || op == "replace") {
        if (!g.is_null() && g["status"] != "complete" && op != "replace")
            return std::unexpected("An unfinished goal exists. Use /goal next or /goal replace.");
        archive(s, "replaced");
        g = {{"objective", line},
             {"status", "active"},
             {"turnsUsed", 0},
             {"tokensUsed", 0},
             {"timeUsedSeconds", 0}};
        g.update(limits);
    } else {
        if (g.is_null())
            return std::unexpected("No current goal");
        if (op == "clear" || op == "cancel") {
            archive(s, "cancelled");
            g = nullptr;
        } else if (op == "edit") {
            if (g["status"] == "complete") {
                archive(s, "complete");
                g["turnsUsed"] = g["timeUsedSeconds"] = g["tokensUsed"] = 0;
                g["status"] = "active";
            }
            g["objective"] = line;
        } else if (g["status"] == "complete")
            return std::unexpected("Create a new goal after completion");
        else if (op == "pause")
            g["status"] = "paused";
        else if (op == "resume") {
            if (active())
                return std::unexpected("Goal already active");
            g["status"] = "active";
        } else if (op == "budget" && line == "off") {
            g.erase("tokenBudget");
        } else {
            auto value = number(line);
            if (value < 1)
                return std::unexpected("Enter a positive whole number");
            g[op == "budget" ? "tokenBudget" : op == "time" ? "timeBudget" : "turnLimit"] = value;
        }
    }
    if (apply) {
        auto result = apply(op, g);
        if (!result)
            return result;
        if (!result->is_null() && !valid(*result))
            return std::unexpected("Malformed goal reply");
        g = *result;
    }
    return save(std::move(s));
}
std::string Goals::describe(const Json& state) {
    std::ostringstream out;
    const auto& g = state.at("goal");
    if (!valid(g))
        out << "No current goal";
    else {
        out << g.value("status", "") << " · " << g.value("objective", "");
        for (auto [key, label] : {std::pair{"turnsUsed", "Turns"},
                                  {"turnLimit", "Turn limit"},
                                  {"tokensUsed", "Tokens"},
                                  {"tokenBudget", "Token budget"},
                                  {"timeUsedSeconds", "Seconds"},
                                  {"timeBudget", "Time limit (s)"}})
            if (g.contains(key) && g[key].is_number())
                out << "\n" << label << ": " << g[key];
        if (g.contains("tokenBudget") && g["tokenBudget"].is_number())
            out << "\nRemaining tokens: " << std::max(0LL, g.value("tokenBudget", 0LL) - g.value("tokensUsed", 0LL));
        if (g.contains("note") && g["note"].is_string())
            out << "\n" << g.value("note", "");
    }
    int i = 0;
    for (const auto& item : state.at("queue"))
        out << "\nNext " << ++i << " · " << item.get<std::string>();
    i = 0;
    for (const auto& item : state.at("history"))
        out << "\nHistory " << ++i << " · " << item.value("status", "") << " · "
            << item.value("objective", "");
    return out.str();
}
} // namespace workbench
