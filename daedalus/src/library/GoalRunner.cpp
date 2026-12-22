#include <daedalus/GoalRunner.h>
#include <daedalus/Agent.h>
#include <daedalus/default_paths.h>
#include <daedalus/types/BaseTool.h>
#include <chrono>
#include <stdexcept>

namespace daedalus {
using Json = nlohmann::json;
using workbench::Goals;
struct GoalRunner::State {
    explicit State(const std::filesystem::path& file) : book(file, true) {}
    Goals book;
    std::string decision, evidence;
    bool pursuing = false;
};
// Tool calls can report evidence only. User authority to begin, resume,
// replace, change limits and clear lives in the host command channel.
class GoalRunner::Tool final : public BaseTool {
    std::weak_ptr<State> state;
    bool update;

  public:
    Tool(const std::shared_ptr<State>& s, bool u) : state(s), update(u) {}
    std::string get_name() const override { return update ? "update_goal" : "get_goal"; }
    std::string get_description() const override {
        return update ? "Report progress, verified completion, or a blocker with supporting evidence for the "
                        "current goal."
                      : "Inspect the current user-authorized goal and its limits.";
    }
    Json get_definition() const override {
        Json params = {{"type", "object"}, {"properties", Json::object()}, {"additionalProperties", false}};
        if (update) {
            params["properties"] = {
                {"status", {{"type", "string"}, {"enum", {"progress", "complete", "blocked"}}}},
                {"evidence", {{"type", "string"}}}};
            params["required"] = {"status", "evidence"};
        }
        return {
            {"type", "function"},
            {"function", {{"name", get_name()}, {"description", get_description()}, {"parameters", params}}}};
    }
    Json execute(const Json& args, HostToolContext&) override {
        auto s = state.lock();
        if (!s)
            return {{"status", "error"}, {"error", "No goal session"}};
        if (!update)
            return {{"status", "success"}, {"goal", s->book.current()}};
        if (!s->pursuing || !s->book.active())
            return {{"status", "error"}, {"error", "No active goal step"}};
        auto status = args.value("status", "");
        auto proof = args.value("evidence", "");
        if ((status != "progress" && status != "complete" && status != "blocked") ||
            proof.find_first_not_of(" \r\n\t") == std::string::npos || proof.size() > 4000)
            return {{"status", "error"}, {"error", "Provide a valid decision and concise evidence"}};
        s->decision = status;
        s->evidence = proof;
        return {{"status", "success"}, {"recorded", status}};
    }
};
GoalRunner::GoalRunner(Agent& agent)
    : agent_(agent), state_(std::make_shared<State>(
                         resolve_agent_dir(agent.config().project_root, agent.agent_name()) / "goals.json")) {
    agent_.register_tool(std::make_unique<Tool>(state_, false));
    agent_.register_tool(std::make_unique<Tool>(state_, true));
}
Goals::Result GoalRunner::command(std::string line) {
    return state_->book.command(std::move(line), [](const std::string&, Json g) -> Goals::Result {
        if (!g.is_null() && !g.contains("turnLimit"))
            g["turnLimit"] = 20;
        if (!g.is_null() && g["status"] == "active" &&
            (g.value("turnsUsed", 0LL) >= g.value("turnLimit", 20LL) ||
             g.value("tokensUsed", 0LL) >= g.value("tokenBudget", INT64_MAX) ||
             g.value("timeUsedSeconds", 0LL) >= g.value("timeBudget", INT64_MAX)))
            return std::unexpected("Increase the exhausted budget before resuming");
        return g;
    });
}
bool GoalRunner::pending() const { return state_->book.active() && !agent_.verifier_active(); }
void GoalRunner::run_one_turn() {
    auto& s = *state_;
    if (!pending() || agent_.pending_count() || agent_.pending_steer_count()) {
        agent_.run_one_turn();
        if (s.book.active() && (agent_.state() == AgentState::Cancelled ||
                                agent_.state() == AgentState::Error || agent_.turn_had_terminal_error()))
            (void)command("pause");
        return;
    }
    auto goal = s.book.current();
    s.decision.clear();
    s.evidence.clear();
    const auto before = agent_.goal_usage();
    const auto start = std::chrono::steady_clock::now();
    agent_.submit_user_message(
        "Pursue the authorized goal: " + goal.value("objective", "") +
            "\nPrevious evidence: " + goal.value("note", "None") +
            "\nWork toward the objective. Before ending this turn call update_goal with evidence. "
            "Use complete only after checking the outcome, blocked for missing input, progress only after "
            "concrete work. "
            "Never change permissions or the objective.",
        {}, "trigger:goal");
    s.pursuing = true;
    try {
        agent_.run_one_turn();
    } catch (...) {
        s.pursuing = false;
        (void)command("pause");
        throw;
    }
    s.pursuing = false;
    const auto after = agent_.goal_usage();
    goal["turnsUsed"] = goal.value("turnsUsed", 0LL) + 1;
    goal["tokensUsed"] = goal.value("tokensUsed", 0LL) + (after.first - before.first);
    goal["timeUsedSeconds"] =
        goal.value("timeUsedSeconds", 0LL) +
        std::chrono::ceil<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();
    const auto prior = goal.value("note", "");
    auto stop = [&](const std::string& status, const std::string& note) {
        goal["status"] = status;
        goal["note"] = note;
    };
    if (agent_.state() == AgentState::Cancelled || agent_.state() == AgentState::Error ||
        agent_.turn_had_terminal_error())
        stop("paused", "Interrupted or failed");
    else if (s.decision == "complete" || s.decision == "blocked")
        stop(s.decision, s.evidence);
    else if (s.decision != "progress" || prior == s.evidence || after.second == before.second)
        stop("blocked", "No new work and progress evidence. Review before resuming.");
    else if (goal["turnsUsed"] >= goal.value("turnLimit", 20LL) ||
             goal["tokensUsed"] >= goal.value("tokenBudget", INT64_MAX) ||
             goal["timeUsedSeconds"] >= goal.value("timeBudget", INT64_MAX) ||
             (goal.contains("tokenBudget") && after.first == before.first))
        stop("budgetLimited", "Limit reached or token usage unavailable. " + s.evidence);
    else
        goal["note"] = s.evidence;
    auto saved = s.book.observe(goal);
    if (!saved)
        throw std::runtime_error(saved.error());
    if (s.book.advance()) {
        auto next = command("start");
        if (!next)
            throw std::runtime_error(next.error());
    }
}
} // namespace daedalus
