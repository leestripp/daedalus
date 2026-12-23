// SPDX-License-Identifier: BSL-1.0
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "streaming_agent_fixture.h"

TEST_CASE("streaming turn reports usage from the final SSE trailer") {
    streaming_test::Fixture turn;
    turn.run();
    CHECK_FALSE(turn.sink->answer.empty());
    CHECK(turn.sink->logs.load() > 0);
    CHECK(turn.sink->usage_warnings.load() == 0);
    CHECK(turn.stats.prompt_tokens == 31);
    CHECK(turn.stats.completion_tokens == 2);
    CHECK(turn.stats.total_tokens == 33);
    CHECK(turn.stats.response_tokens == 33);
}

TEST_CASE("a null usage trailer warns once without losing or retrying the answer") {
    streaming_test::Fixture turn;
    turn.run(streaming_test::Scenario::NullUsage);
    CHECK(turn.sink->answer == "QQ7Z91");
    CHECK(turn.sink->usage_warnings.load() == 1);
    // total_tokens may still carry a local context estimate.
    CHECK_FALSE(turn.stats.response_tokens.has_value());
}
