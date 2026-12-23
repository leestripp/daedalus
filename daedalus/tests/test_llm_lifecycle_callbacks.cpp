// SPDX-License-Identifier: BSL-1.0
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "streaming_agent_fixture.h"

TEST_CASE("no model produces no LLM lifecycle callbacks") {
    streaming_test::Fixture turn;
    turn.run(streaming_test::Scenario::NoModel);
    CHECK(turn.sink->events.empty());
}

TEST_CASE("one streaming request brackets the assistant deltas exactly once") {
    streaming_test::Fixture turn;
    turn.run();
    const std::vector<std::string> expected{"wait", "response", "delta", "delta", "finish"};
    CHECK(turn.sink->events == expected);
}
