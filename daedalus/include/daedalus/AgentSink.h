/**
 * @file daedalus/AgentSink.h
 * @brief Callback interface that host applications implement to receive
 *        events from the agent and to answer blocking I/O requests.
 *
 * AgentSink is the *only* way the library talks to the outside world.
 * All logging, streaming text, tool lifecycle, state transitions, and
 * host I/O requests (user input, command approval) flow through here.
 *
 * Default implementations of every method are no-ops (or sane defaults),
 * so hosts only override what they care about. The methods marked
 * "MANDATORY" in the comments below are not — they all have defaults —
 * but a typical host will want to override on_log at minimum.
 *
 * Threading: most methods are called on the agent's worker thread. The
 * streaming methods on_assistant_delta and on_llm_response_started may be
 * called from the HTTP worker thread that receives SSE chunks. Hosts that
 * need to touch UI frameworks with thread affinity (GTK, Qt) MUST marshal
 * the call to the UI thread before acting.
 */
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "daedalus/types/AgentState.h"
#include "daedalus/types/ErrorKind.h"
#include "daedalus/types/LogLevel.h"
#include "daedalus/types/ApprovalSource.h"

namespace daedalus {

class AgentSink {
public:
    virtual ~AgentSink() = default;

    // ------------------------------------------------------------------
    // Streaming output
    // ------------------------------------------------------------------

    /// @brief A chunk of assistant text streamed from the LLM.
    /// Called repeatedly as tokens arrive. Empty chunks are possible.
    virtual void on_assistant_delta(std::string_view text) noexcept
    {
        (void)text;
    }

    // ------------------------------------------------------------------
    // Tool lifecycle
    // ------------------------------------------------------------------

    /// @brief A tool call is about to be executed. `call_id` is the
    /// OpenAI-style identifier for this specific invocation (empty
    /// string if the caller has no id); sinks that want to correlate
    /// `on_tool_progress` / `on_tool_result` events with the
    /// originating call should key off it.
    virtual void on_tool_call(std::string_view name,
                              std::string_view call_id,
                              const nlohmann::json& args) noexcept
    {
        (void)call_id;
        return on_tool_call(name, args);   // default delegates to 2-arg
    }

    /// @brief Back-compat 2-arg overload. Sinks that don't need the
    /// call_id can keep overriding only this version — the 3-arg
    /// default above forwards here.
    virtual void on_tool_call(std::string_view name,
                              const nlohmann::json& args) noexcept
    {
        (void)name; (void)args;
    }

    /// @brief A tool call has finished (success or failure indicated in result).
    virtual void on_tool_result(std::string_view name,
                                std::string_view call_id,
                                const nlohmann::json& result) noexcept
    {
        (void)call_id;
        return on_tool_result(name, result);
    }

    /// @brief Back-compat 2-arg overload.
    virtual void on_tool_result(std::string_view name,
                                const nlohmann::json& result) noexcept
    {
        (void)name; (void)result;
    }

    /// @brief A tool emitted a progress event during execution. Only
    /// tools that opt in (by overriding the 3-arg `BaseTool::execute`
    /// overload) emit this — for them, it fires between
    /// `on_tool_call` and `on_tool_result`. Default: no-op.
    ///
    /// `progress` JSON shape:
    ///   {
    ///     "stage":   "starting" | "executing" | "output" | "finalizing" | "done",
    ///     "percent": 0..100,            // optional
    ///     "message": "human-readable",  // optional
    ///     "output_chunk": "..."         // optional, live sanitised output
    ///   }
    ///
    /// The "output_chunk" stage is emitted by execute_bash (and potentially
    /// other long-running tools) to stream live stdout/stderr to the host.
    /// The chunk has already been sanitised so it is safe to print to a TTY.
    virtual void on_tool_progress(std::string_view name,
                                  std::string_view call_id,
                                  const nlohmann::json& progress) noexcept
    {
        (void)call_id;
        return on_tool_progress(name, progress);
    }

    /// @brief Back-compat 2-arg overload.
    virtual void on_tool_progress(std::string_view name,
                                  const nlohmann::json& progress) noexcept
    {
        (void)name; (void)progress;
    }

    // ------------------------------------------------------------------
    // LLM request lifecycle
    // ------------------------------------------------------------------

    /// @brief The agent has dispatched an LLM request and is now waiting
    /// for the response. Hosts can use this to start a "thinking" spinner.
    /// Always paired with a later on_llm_request_finished().
    virtual void on_llm_wait_started() noexcept {}

    /// @brief The LLM has started responding. For streaming responses this
    /// fires on the first token/chunk; for non-streaming responses it fires
    /// when the complete response body has been received. Hosts can use
    /// this to switch from a "waiting" spinner to streaming output.
    virtual void on_llm_response_started() noexcept {}

    /// @brief The LLM request/response cycle has ended, regardless of
    /// whether it succeeded, failed, or was cancelled. This always pairs
    /// with a preceding on_llm_wait_started().
    virtual void on_llm_request_finished() noexcept {}

    // ------------------------------------------------------------------
    // State / lifecycle
    // ------------------------------------------------------------------

    /// A library-originated message (currently a background process exit)
    /// has been added to the Agent's pending queue and needs a turn.
    ///
    /// Called on the background monitor thread. The host MUST schedule
    /// Agent::run_one_turn() on its normal driving thread; it MUST NOT submit
    /// the message again. If a turn is already running, arrange for the queue
    /// to be drained when that turn finishes. Default no-op preserves source
    /// compatibility for hosts that provide their own scheduling.
    virtual void on_turn_requested(std::string_view source) noexcept
    {
        (void)source;
    }

    /// @brief A background process reached a terminal state. `result` carries
    /// its process_id, final status, exit/signal details, and bounded output.
    /// Natural exit is delivered on the driving thread immediately after the
    /// original transcript result is finalized (or on the direct tool thread
    /// when no model client exists); explicit stop uses the tool thread.
    /// Hosts can use process_id to update the
    /// original pending background-tool placeholder in place. Default no-op.
    virtual void on_background_process_completed(
        std::string_view process_id,
        const nlohmann::json& result) noexcept
    {
        (void)process_id;
        (void)result;
    }

    /// @brief Agent transitioned from one state to another. `to` is the
    /// cast-to-int value of the new AgentState.
    /// @note Legacy int protocol — prefer the typed overload below. Both
    ///       fire for every transition (the typed default forwards here),
    ///       so existing hosts that override only this one keep working.
    virtual void on_state_change(int /*from*/, int /*to*/) noexcept {}

    /// @brief §STATECHANGE-TYPED (2026-09-10, MonkeyByte REQ-5): type-safe
    /// overload taking AgentState directly — no host-side cast, no risk
    /// of the enum and the int protocol drifting. The default
    /// implementation forwards to the legacy int overload above, so
    /// hosts may override either one (or both, if they want distinct
    /// handling). Planned to become the only signature at the next
    /// major version.
    virtual void on_state_change(daedalus::AgentState from,
                                 daedalus::AgentState to) noexcept {
        on_state_change(static_cast<int>(from), static_cast<int>(to));
    }

    /// @brief An LLM/API error occurred. This is the structured error
    /// channel: unlike on_log (free-form diagnostics), on_error carries a
    /// machine-readable ErrorKind so hosts can *act* on failures — show an
    /// error banner, back off, switch model, or abort the session.
    ///
    /// `will_retry` is true when the library will attempt the request again
    /// (transient failure); false means the failure is terminal for this
    /// turn. Terminal LLM failures still end the turn with public
    /// AgentState::Done (the internal state machine has no error state) —
    /// since §TURN-ERROR (2026-09-10) hosts can query
    /// Agent::turn_had_terminal_error() / Agent::last_error() after
    /// run_one_turn() returns instead of tracking on_error themselves.
    ///
    /// Threading: may be called on the HTTP worker thread (same rule as
    /// on_assistant_delta) as well as the agent worker thread.
    ///
    /// Default: forwards to on_log(LogLevel::Error, message), so existing
    /// hosts that only override on_log see identical output.
    virtual void on_error(daedalus::ErrorKind kind,
                          std::string_view message,
                          bool will_retry) noexcept;

    /// @brief Free-form log message from the agent.
    /// Default: writes to stderr. Hosts typically override this.
    virtual void on_log(daedalus::LogLevel level,
                        std::string_view message) noexcept;

    /// @brief Context was just compacted. Both token counts are local
    ///        history estimates from the same Messages estimator, not
    ///        provider-reported usage.
    virtual void on_compaction(std::size_t /*before_tokens*/,
                               std::size_t /*after_tokens*/) noexcept {}

    /// @brief Agent wants the terminal to flash / system to beep.
    /// Default: no-op. CLI/TUI may ring the bell, web may play a sound.
    virtual void on_bell() noexcept {}

    // ------------------------------------------------------------------
    // Blocking host I/O requests
    //
    // These are called on the agent's worker thread. They may block.
    // Hosts that cannot block (UI thread, async event loop) MUST
    // implement these by posting to the appropriate event loop and
    // waiting for the response synchronously on the worker thread,
    // or by returning an immediate fallback.
    //
    // These methods are not noexcept precisely so hosts CAN throw
    // to abort the current turn if input/approval fails.
    // ------------------------------------------------------------------

    /// @brief The execute_bash tool wants permission to run a command.
    /// @return true to approve, false to deny.
    /// @throws Anything to abort the turn.
    virtual bool request_command_approval(std::string_view command)
    {
        (void)command;
        return false;
    }

    /// @brief §BUG-008: a command was approved WITHOUT calling
    ///        request_command_approval() — via auto-approve mode or one of
    ///        the approval caches. Purely informational; the command will
    ///        run regardless. Default: no-op, so existing hosts are
    ///        unaffected. Override to render the bypass in your UI or to
    ///        audit it.
    virtual void on_command_auto_approved(
        std::string_view command,
        daedalus::ApprovalSource source) noexcept
    {
        (void)command; (void)source;
    }
};

}  // namespace daedalus