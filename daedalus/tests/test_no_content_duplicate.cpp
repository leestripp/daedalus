// SPDX-License-Identifier: BSL-1.0
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "streaming_agent_fixture.h"
#include <algorithm>

TEST_CASE("the completed message does not repeat streamed assistant text") {
    streaming_test::Fixture turn;
    turn.run();
    CHECK(turn.sink->answer == "QQ7Z91");
    CHECK(std::count(turn.sink->events.begin(), turn.sink->events.end(), "delta") == 2);
}
