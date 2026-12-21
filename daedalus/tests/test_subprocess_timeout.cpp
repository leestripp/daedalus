/**
 * @file test_subprocess_timeout.cpp
 * @brief §SUBPROC-EOF-HANG / §SUBPROC-DRAIN-HANG regression tests
 *        (daedalus_bugs.md BUG 2, MonkeyByte 2026-09-01).
 *
 * Two infinite hangs in Subprocess::execute_combined:
 *
 *  Hang A — EOF branch: if the direct child closes its inherited pipe fds
 *  but keeps running (`exec sleep 300 >&- 2>&-`), both pipes hit EOF while
 *  the child is alive; the branch then did a blocking waitpid() that never
 *  consulted the configured timeout.
 *
 *  Hang B — timeout drain: after kill_group() (killpg), a grandchild that
 *  escaped the process group (setsid) keeps the pipe write ends open, so
 *  EOF never arrives; the drain loop had no iteration cap (and used &&).
 *
 * Pre-fix, cases 3 and 4 hang forever (run pre-fix under an external
 * `timeout` wrapper to observe). Post-fix both return promptly with
 * timed_out == true.
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "core/Subprocess.h"

#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <stop_token>
#include <thread>

namespace {

// §SUBPROC (2026-12-21) Only this test owns the write end. Its children
// block on read until killed or released by EOF, even if they call setsid.
// POLLERR on the writer proves all inherited readers have gone away.
struct ChildGate {
    int ends[2]{-1, -1};

    ChildGate() {
        REQUIRE(pipe(ends) == 0);
        REQUIRE(fcntl(ends[1], F_SETFD, FD_CLOEXEC) == 0);
    }
    ChildGate(const ChildGate&) = delete;
    ChildGate& operator=(const ChildGate&) = delete;
    ~ChildGate() {
        if (ends[0] >= 0) close(ends[0]);
        close(ends[1]);
    }

    std::string wait_command() const {
        return "read unused < /dev/fd/" + std::to_string(ends[0]);
    }

    void check_readers(bool expected) {
        close(ends[0]);
        ends[0] = -1;
        pollfd writer{ends[1], 0, 0};
        const int ready = poll(&writer, 1, expected ? 0 : 1000);
        REQUIRE(ready >= 0);
        CHECK(ready == (expected ? 0 : 1));
        CHECK(writer.revents == (expected ? 0 : POLLERR));
    }
};

double run_timed(const std::string& cmd, int timeout_ms, SubprocessResult& out) {
    const auto t0 = std::chrono::steady_clock::now();
    out = Subprocess::execute_combined(cmd, "", timeout_ms);
    const auto t1 = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(t1 - t0).count();
}

} // namespace

TEST_CASE("subprocess: normal command returns output and exit code") {
    SubprocessResult r;
    const double secs = run_timed("echo hello-subprocess-test", 5000, r);
    CHECK(secs < 10.0);
    CHECK_FALSE(r.timed_out);
    CHECK(r.exit_code == 0);
    CHECK(r.stdout.find("hello-subprocess-test") != std::string::npos);
}

TEST_CASE("subprocess: nonzero exits and signals survive normal output draining") {
    SubprocessResult nonzero;
    run_timed("printf 'failure-output'; exit 7", 5000, nonzero);
    CHECK_FALSE(nonzero.timed_out);
    CHECK_FALSE(nonzero.signaled);
    CHECK(nonzero.exit_code == 7);
    CHECK(nonzero.stdout.find("failure-output") != std::string::npos);

    SubprocessResult empty_failure;
    run_timed("exit 9", 5000, empty_failure);
    CHECK(empty_failure.exit_code == 9);
    CHECK(empty_failure.stdout.empty());

    SubprocessResult signaled;
    run_timed("kill -TERM $$", 5000, signaled);
    CHECK(signaled.signaled);
    CHECK(signaled.signal == SIGTERM);
    CHECK(signaled.exit_code == -1);
}

TEST_CASE("subprocess: plain timeout kills a blocked child promptly") {
    SubprocessResult r;
    ChildGate gate;
    const double secs = run_timed(gate.wait_command(), 1000, r);
    gate.check_readers(false);
    // kill_group gives 100ms grace + reap slack; 10s is generous.
    CHECK(secs < 10.0);
    CHECK(r.timed_out);
}

TEST_CASE("subprocess: §SUBPROC-EOF-HANG — child that closed its fds still honours the timeout") {
    // Direct child closes stdout/stderr but keeps running: both pipes hit
    // EOF while the child is alive. Pre-fix this blocked in waitpid()
    // forever, ignoring the 2000ms timeout.
    SubprocessResult r;
    ChildGate gate;
    const double secs = run_timed("exec >&- 2>&-; " + gate.wait_command(), 2000, r);
    gate.check_readers(false);
    CHECK(secs < 15.0);
    CHECK(r.timed_out);
}

TEST_CASE("subprocess: §BASH-CANCEL — stop_token kills a blocked child instantly") {
    // User-facing stop must interrupt a synchronous execute_bash without
    // waiting for the tool timeout (which can be an hour). Request stop
    // from another thread 200ms into a 600s run; the poll loop should
    // kill the process group and return within a couple of seconds.
    ChildGate gate;
    std::stop_source source;
    SubprocessResult r;
    const auto t0 = std::chrono::steady_clock::now();
    std::jthread stopper([src = source]() mutable {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        src.request_stop();
    });
    r = Subprocess::execute_combined(gate.wait_command(), "", 600000, source.get_token());
    stopper.join();
    const double secs = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - t0).count();
    CHECK(secs < 5.0);
    CHECK(r.cancelled);
    CHECK_FALSE(r.timed_out);
    // The child was actually killed, not merely abandoned.
    gate.check_readers(false);
}

TEST_CASE("subprocess: §BASH-CANCEL — stop_token honoured on the EOF branch too") {
    // Same cancel guarantee when the child has closed its inherited pipe
    // fds (the §SUBPROC-EOF-HANG branch): both pipes EOF while the child
    // blocks on read; cancel must still kill it instantly.
    ChildGate gate;
    std::stop_source source;
    const auto t0 = std::chrono::steady_clock::now();
    std::jthread stopper([src = source]() mutable {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        src.request_stop();
    });
    SubprocessResult r =
        Subprocess::execute_combined("exec >&- 2>&-; " + gate.wait_command(), "", 600000,
                                     source.get_token());
    stopper.join();
    const double secs = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - t0).count();
    CHECK(secs < 5.0);
    CHECK(r.cancelled);
    CHECK_FALSE(r.timed_out);
    gate.check_readers(false);
}

TEST_CASE("subprocess: §SUBPROC-DRAIN-HANG — setsid grandchild holding pipes cannot hang the timeout path") {
    // Grandchild escapes the process group (setsid) and inherits the pipe
    // write ends; killpg() cannot reach it, so EOF never arrives. Pre-fix
    // the timeout branch's drain loop spun forever.
    SubprocessResult r;
    ChildGate gate;
    const auto cmd = "setsid sh -c 'echo detached; " + gate.wait_command() + "' & wait";
    const double secs = run_timed(cmd, 2000, r);
    CHECK(r.stdout.find("detached") != std::string::npos);
    CHECK(secs < 15.0);
    CHECK(r.timed_out);
    // Prove the detached reader survived killpg before releasing it by EOF.
    gate.check_readers(true);
}
