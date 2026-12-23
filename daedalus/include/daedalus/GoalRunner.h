#pragma once
#include <workbench/Goals.h>
#include <memory>

namespace daedalus {
class Agent;
// Opt-in native goal driver. Own on the same thread as Agent::run_one_turn.
// The host runs at most one step at each idle boundary, after user input.
class GoalRunner {
  public:
    explicit GoalRunner(Agent&);
    workbench::Goals::Result command(std::string line);
    // Apply the user-supplied fields of a thread/goal/set request atomically.
    workbench::Goals::Result set_goal(const nlohmann::json& fields);
    bool pending() const;
    void run_one_turn();

  private:
    struct State;
    class Tool;
    Agent& agent_;
    std::shared_ptr<State> state_;
};
} // namespace daedalus
