#include <daedalus/GoalRunner.h>
#include <daedalus/Agent.h>
#include <daedalus/default_paths.h>
#include <daedalus/types/BaseTool.h>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <stdexcept>

namespace daedalus {
using Json = nlohmann::json;
using workbench::Goals;
struct GoalRunner::State {
    State(Agent& a, const std::filesystem::path& file) : agent(a), book(file, true) {}
    Agent& agent;
    Goals book;
    using Clock = std::chrono::steady_clock;
    Clock::time_point start;
    std::pair<std::int64_t, std::int64_t> before;
    std::string evidence;
    bool finished = false;
    bool pursuing = false;

    void begin() {
        before = agent.goal_usage();
        start = Clock::now();
        evidence.clear();
        finished = false;
    }
    Json snapshot(bool final = false) const {
        auto g = book.current();
        if (book.active()) {
            g["tokensUsed"] = g.value("tokensUsed", 0LL) + (agent.goal_usage().first - before.first);
            auto elapsed = Clock::now() - start;
            auto seconds = final ? std::chrono::ceil<std::chrono::seconds>(elapsed)
                                 : std::chrono::duration_cast<std::chrono::seconds>(elapsed);
            g["timeUsedSeconds"] = g.value("timeUsedSeconds", 0LL) + seconds.count();
            if (pursuing)
                g["turnsUsed"] = g.value("turnsUsed", 0LL) + 1;
        }
        return g;
    }
    Json response() const {
        auto g = snapshot();
        Json result = {{"status", "success"}, {"goal", g}, {"remainingTokens", nullptr},
                       {"completionBudgetReport", nullptr}};
        if (g.contains("tokenBudget"))
            result["remainingTokens"] = std::max(0LL, g.value("tokenBudget", 0LL) - g.value("tokensUsed", 0LL));
        if (g.is_object() && g["status"] == "complete")
            result["completionBudgetReport"] = "Report elapsed seconds and tokens used against any budget.";
        return result;
    }
    Goals::Result apply(const std::string& op, Json g, const Json& fields);
    Goals::Result command(std::string line, const Json& fields = Json::object());
    Goals::Result save(Json goal) {
        goal["updatedAt"] = std::time(nullptr);
        return book.observe(std::move(goal));
    }
};
// §Goals (2026-12-23) Creation uses the same limits and conflict checks as /goal.
class GoalRunner::Tool final : public BaseTool {
    std::weak_ptr<State> state;
    std::string name;

  public:
    Tool(const std::shared_ptr<State>& s, std::string n) : state(s), name(std::move(n)) {}
    std::string get_name() const override { return name; }
    std::string get_description() const override {
        if (name == "create_goal")
            return "Create and start a persistent goal when the user requests one. Check get_goal first. For existing work use update_goal with progress and evidence.";
        if (name == "get_goal")
            return "Inspect the current goal and its limits.";
        return "Complete only after verifying every requirement. Block only after the same obstacle "
               "persists for three consecutive turns. Pause only on explicit user request. "
               "Use progress with evidence in any turn for an active goal, including the creation turn.";
    }
    Json get_definition() const override {
        Json params = {{"type", "object"}, {"properties", Json::object()}, {"additionalProperties", false}};
        if (name == "create_goal") {
            params["properties"]["objective"] = {{"type", "string"}, {"description", "Objective (1–4000 characters)"}};
            params["properties"]["token_budget"] = {{"type", "integer"}, {"minimum", 1},
                {"maximum", 1000000000000LL}, {"description", "Only if the user specified a token budget"}};
            params["required"] = {"objective"};
        } else if (name == "update_goal") {
            params["properties"] = {
                {"status", {{"type", "string"}, {"enum", {"progress", "complete", "blocked", "paused"}}}},
                {"evidence", {{"type", "string"}}}};
            params["required"] = {"status"};
        }
        return {
            {"type", "function"},
            {"function", {{"name", get_name()}, {"description", get_description()}, {"parameters", params}}}};
    }
    Json execute(const Json& args, HostToolContext&) override {
        auto s = state.lock();
        if (!s)
            return {{"status", "error"}, {"error", "No goal session"}};
        if (name == "get_goal")
            return s->response();
        if (name == "create_goal") {
            if (!args.contains("objective") || !args["objective"].is_string())
                return {{"status", "error"}, {"error", "Provide an objective string"}};
            if (s->finished)
                return {{"status", "error"}, {"error", "Wait for the next turn before starting a new goal"}};
            const auto& text = args["objective"].get_ref<const std::string&>();
            if (std::ranges::count_if(text, [](unsigned char c) { return (c & 0xc0) != 0x80; }) > 4000)
                return {{"status", "error"}, {"error", "Objective exceeds 4000 characters"}};
            std::string cmd = "create ";
            if (args.contains("token_budget") && !args["token_budget"].is_null()) {
                const auto& budget = args["token_budget"];
                if (!budget.is_number_integer() || budget < 1 || budget > 1000000000000LL)
                    return {{"status", "error"}, {"error", "Invalid token budget"}};
                cmd += "--tokens " + budget.dump() + " ";
            }
            if (s->book.active()) {
                auto current = s->response();
                if (s->book.current()["objective"] == text && !args.contains("token_budget")) {
                    current["alreadyActive"] = true;
                    return current;
                }
                current["status"] = "error";
                current["error"] = "An active goal exists. Use update_goal with progress and evidence for "
                                   "this work. Only the user can queue or replace a different objective.";
                return current;
            }
            auto result = s->command(cmd + "-- " + text);
            if (!result)
                return {{"status", "error"}, {"error", result.error()}};
            s->begin();
            return s->response();
        }
        if (!s->book.active())
            return {{"status", "error"}, {"error", "No active goal"}};
        if (!args.contains("status") || !args["status"].is_string() ||
            (args.contains("evidence") && !args["evidence"].is_string()))
            return {{"status", "error"}, {"error", "Expected status and optional evidence strings"}};
        auto status = args.value("status", "");
        auto proof = args.value("evidence", "");
        if ((status != "progress" && status != "complete" && status != "blocked" && status != "paused") ||
            proof.size() > 4000 || (args.contains("evidence") && proof.find_first_not_of(" \r\n\t") == proof.npos))
            return {{"status", "error"}, {"error", "Provide a valid status and concise evidence"}};
        if (status == "progress") {
            if (proof.empty())
                return {{"status", "error"}, {"error", "Provide evidence of progress"}};
            // §Goals (2026-12-23) Persist the note immediately, but charge usage
            // once at turn end. A subsequent get_goal sees this update.
            auto goal = s->book.current();
            goal["note"] = proof;
            if (auto saved = s->save(goal); !saved)
                return {{"status", "error"}, {"error", saved.error()}};
            s->evidence = proof;
        } else {
            auto goal = s->snapshot(true);
            goal["status"] = status;
            goal.erase("stalledTurns");
            goal.erase("note");
            if (!proof.empty())
                goal["note"] = proof;
            if (auto saved = s->save(goal); !saved)
                return {{"status", "error"}, {"error", saved.error()}};
            s->finished = true;
        }
        auto result = s->response();
        result["recorded"] = status;
        return result;
    }
};
GoalRunner::GoalRunner(Agent& agent)
    : agent_(agent), state_(std::make_shared<State>(agent,
                         resolve_agent_dir(agent.config().project_root, agent.agent_name()) / "goals.json")) {
    for (auto name : {"get_goal", "create_goal", "update_goal"})
        agent_.register_tool(std::make_unique<Tool>(state_, name));
}
Goals::Result GoalRunner::command(std::string line) {
    return state_->command(std::move(line));
}
Goals::Result GoalRunner::set_goal(const Json& fields) {
    const auto& current = state_->book.current();
    if (fields.contains("objective") && !fields["objective"].is_null()) {
        if (!fields["objective"].is_string())
            return std::unexpected("Expected an objective string");
        auto text = fields["objective"].get<std::string>();
        return state_->command((current.is_null() ? "create -- " : "edit ") + text, fields);
    }
    if (current.is_null() || current["status"] == "complete")
        return std::unexpected("Provide an objective to start a goal");
    auto updated = state_->apply("set", current, fields);
    if (!updated)
        return updated;
    return state_->book.observe(*updated);
}
Goals::Result GoalRunner::State::command(std::string line, const Json& fields) {
    return book.command(std::move(line), [&](const std::string& op, Json g) {
        return apply(op, std::move(g), fields);
    });
}
Goals::Result GoalRunner::State::apply(const std::string& op, Json g, const Json& fields) {
    if (g.is_null())
        return g;
    if (fields.contains("tokenBudget")) {
        const auto& amount = fields["tokenBudget"];
        if (amount.is_null())
            g.erase("tokenBudget");
        else if (amount.is_number_integer() && amount > 0 && amount <= 1000000000000LL)
            g["tokenBudget"] = amount;
        else
            return std::unexpected("Invalid token budget");
    }
    if (fields.contains("status") && !fields["status"].is_null()) {
        if (fields["status"] != "active" && fields["status"] != "paused")
            return std::unexpected("Use active or paused");
        g["status"] = fields["status"];
    }
    if (op == "resume" || op == "edit" || (!book.active() && g["status"] == "active"))
        g.erase("stalledTurns");
    const bool exhausted = g.value("turnsUsed", 0LL) >= g.value("turnLimit", 20LL) ||
                           g.value("tokensUsed", 0LL) >= g.value("tokenBudget", INT64_MAX) ||
                           g.value("timeUsedSeconds", 0LL) >= g.value("timeBudget", INT64_MAX);
    if (op == "edit") {
        g.erase("note");
        if (g["status"] == "budgetLimited" && !exhausted)
            g["status"] = "active";
    }
    g["updatedAt"] = std::time(nullptr);
    if (!g.contains("createdAt") || (op == "edit" && book.current()["status"] == "complete"))
        g["createdAt"] = g["updatedAt"];
    if (!g.contains("turnLimit"))
        g["turnLimit"] = 20;
    if (g["status"] == "active" && exhausted)
        return std::unexpected("Increase the exhausted budget before resuming");
    return g;
}
bool GoalRunner::pending() const { return state_->book.active() && !agent_.verifier_active(); }
void GoalRunner::run_one_turn() {
    auto& s = *state_;
    s.pursuing = pending() && !agent_.pending_count() && !agent_.pending_steer_count();
    s.begin();
    const auto prior = s.book.active() ? s.book.current().value("note", "") : "";
    if (s.pursuing) {
        agent_.submit_user_message(
            "Pursue the authorized goal in this state and respect its limits: " + s.response().dump() +
            "\nCheck each requirement against current evidence before calling update_goal with complete. "
            "Report final usage from the result. Otherwise continue useful work within the limits. "
            "Report progress with new evidence. Try different approaches before reporting blocked. "
            "Only block after the same obstacle persists for three consecutive turns since creation or resume. "
            "Never change permissions or the objective.", {}, "trigger:goal");
    }
    try {
        agent_.run_one_turn();
    } catch (...) {
        if (s.book.active())
            (void)command("pause");
        throw;
    }
    const auto error = agent_.last_error();
    const bool interrupted = agent_.state() == AgentState::Cancelled || agent_.state() == AgentState::Error ||
                             agent_.turn_had_terminal_error();
    // Advance only at the turn boundary. Later calls in the same reply must
    // see the completed goal and cannot accidentally finish the next one.
    if (s.finished && !interrupted && s.book.advance()) {
        if (auto next = command("start"); !next)
            throw std::runtime_error(next.error());
    } else if (s.book.active()) {
        auto goal = s.snapshot(true);
        const auto after = agent_.goal_usage();
        if (interrupted) {
            const bool limited = error && error->kind == ErrorKind::RateLimited;
            goal["status"] = limited ? "usageLimited" : "paused";
            if (!goal.contains("note"))
                goal["note"] = limited ? "Provider rate limit reached. Resume when available." : "Interrupted or failed";
        } else if (goal["turnsUsed"] >= goal.value("turnLimit", 20LL) ||
                   goal["tokensUsed"] >= goal.value("tokenBudget", INT64_MAX) ||
                   goal["timeUsedSeconds"] >= goal.value("timeBudget", INT64_MAX) ||
                   (s.pursuing && goal.contains("tokenBudget") && after.first == s.before.first)) {
            goal["status"] = "budgetLimited";
            goal["note"] = "Limit reached or token usage unavailable. " + s.evidence;
        } else if (s.pursuing) {
            if (after.second > s.before.second && (s.evidence.empty() || s.evidence != prior)) {
                goal.erase("stalledTurns");
                if (!s.evidence.empty())
                    goal["note"] = s.evidence;
            } else {
                auto stalled = goal.value("stalledTurns", 0) + 1;
                goal["stalledTurns"] = stalled;
                if (stalled >= 3) {
                    goal["status"] = "blocked";
                    goal["note"] = "Three consecutive steps without new work. Review before resuming.";
                }
            }
        }
        if (auto saved = s.save(goal); !saved)
            throw std::runtime_error(saved.error());
    }
}
} // namespace daedalus
