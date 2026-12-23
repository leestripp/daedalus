# Embedding daedalus

daedalus ships as a static library (`libdaedalus.a`) that exposes a narrow
public API. This document is the complete embedding guide: minimum viable
host, sink contract, config, lifecycle, cancellation, composition
patterns, and network/MCP integration.

**See also:** `docs/index.md` for a map of all documentation. For
the conversation-history lifecycle (atomic save, write-through
auto-flush, SIGSEGV/SIGABRT handler, drop-last-message recovery),
see `docs/crash_resilience.md`.

daedalus ships as a static library (`libdaedalus.a`) that exposes a narrow
public API. This document is the embedding guide for host applications.

## Minimum viable host

```cpp
#include <daedalus.h>
#include <iostream>

class StdoutSink : public daedalus::AgentSink {
public:
    void on_assistant_delta(std::string_view text) noexcept override {
        std::cout << text << std::flush;
    }
    void on_tool_call(std::string_view name,
                      const nlohmann::json& /*args*/) noexcept override {
        std::cerr << "\n[tool] " << name << " ...\n";
    }
    void on_tool_result(std::string_view name,
                        const nlohmann::json& result) noexcept override {
        std::cerr << "[tool] " << name << " -> " << result.dump() << "\n";
    }
    void on_state_change(int /*from*/, int to) noexcept override {
        std::cerr << "\n[state] "
                  << daedalus::to_string(static_cast<daedalus::AgentState>(to))
                  << "\n";
    }
    void on_log(daedalus::LogLevel lvl, std::string_view msg) noexcept override {
        std::cerr << "[" << daedalus::to_string(lvl) << "] " << msg << "\n";
    }
    bool request_command_approval(std::string_view cmd) override {
        std::cerr << "Approve: " << cmd << " [y/N] " << std::flush;
        char c{}; std::cin.get(c);
        std::cin.ignore(1 << 16, '\n');
        return c == 'y' || c == 'Y';
    }
};

int main() {
    daedalus::AgentConfig cfg;
    cfg.project_root = ".";
    cfg.daedalus_home = daedalus::Paths::global().user_root();   // $XDG_DATA_HOME/daedalus
    cfg.session_id = "demo-session";

    auto sink = std::make_shared<StdoutSink>();
    daedalus::Agent agent(std::move(cfg), sink);
    agent.initialize();

    std::string input;
    while (std::getline(std::cin, input) && input != "/quit") {
        agent.submit_user_message(std::move(input));
        agent.run_one_turn();      // drain queue → loop → stop/cancel/error
        std::cout << '\n';
    }
    // dtor calls shutdown() automatically; explicit call is also fine.
}
```

This deliberately minimal loop has no external wake-up source. A background
completion submitted while it is blocked in `getline()` is consumed by the
next `run_one_turn()` after user input. For proactive delivery while idle,
implement `AgentSink::on_turn_requested()` and wake the host's normal input
scheduler as described in **Wiring your own input source** below.

Prefer CMake's exported target rather than manually reproducing the transitive
OpenSSL, libpng, poppler, threading, and OmniNet dependencies:

```cmake
find_package(Daedalus CONFIG REQUIRED)
target_link_libraries(your_host PRIVATE daedalus::daedalus)
```

For an in-tree host, link the `daedalus` target directly. The core transport is
OmniNet/OpenSSL, not libcurl; the removed curl network classes are unrelated to
this embedding API.

## Lifecycle

| Step | Call | Notes |
|------|------|-------|
| Construct | `Agent(cfg, sink)` | Does not touch network/disk. |
| Initialize | `agent.initialize()` | Opens `SettingsStore`, loads MCP, skills, memory. Idempotent. |
| Drive a turn | `agent.submit_user_message(t)` then `agent.run_one_turn()` | Returns when agent emits `stop()`, errors, or is cancelled. |
| Inspect state | `agent.state()`, `agent.stats()` | Read-only. |
| Cancel | `agent.cancel()` (or `run_one_turn(stop_token)`) | Idempotent. |
| Tear down | `agent.shutdown()` | Idempotent. Called by dtor. |

### The AgentSink Contract

`daedalus::AgentSink` is the **only** way the library talks to the host.
There is no `std::cout`, no `std::cin`, no signal handler, no global
callback. The host implements `AgentSink`, hands a `shared_ptr` to the
`Agent` at construction time, and observes the agent's life as a
sequence of sink calls.

All methods have `{}` defaults. **The only one the host is required to
implement is `on_log`** (and even that has a stderr default). All others
may be left as no-ops.

```cpp
struct daedalus::AgentSink {
    virtual ~AgentSink() = default;

    // Streaming (one per SSE chunk)
    virtual void on_assistant_delta(std::string_view text) noexcept;

    // LLM request lifecycle (precise spinner control)
    virtual void on_llm_wait_started() noexcept;
    virtual void on_llm_response_started() noexcept;
    virtual void on_llm_request_finished() noexcept;

    // Tool lifecycle
    virtual void on_tool_call(std::string_view name,
                              const nlohmann::json& args) noexcept;
    virtual void on_tool_result(std::string_view name,
                                const nlohmann::json& result) noexcept;

    // A background start's original result/card reached its terminal state.
    virtual void on_background_process_completed(
        std::string_view process_id,
        const nlohmann::json& result) noexcept;

    // A library-originated message is queued and needs a driving turn.
    // Schedule only; do not submit its text again.
    virtual void on_turn_requested(std::string_view source) noexcept;

    // State / lifecycle
    virtual void on_state_change(int from, int to) noexcept;
    virtual void on_error(daedalus::ErrorKind kind,
                          std::string_view message,
                          bool will_retry) noexcept;
    virtual void on_log(daedalus::LogLevel level,
                        std::string_view message) noexcept;

    // Host I/O requests (block the agent thread)
    virtual bool        request_command_approval(std::string_view command);

    // Optional notifications
    virtual void on_bell() noexcept;
    virtual void on_compaction(std::size_t before, std::size_t after) noexcept;
    virtual void on_command_auto_approved(std::string_view command,
                                          daedalus::ApprovalSource source) noexcept;
};
```

**Event sequence (typical interactive turn):**

```
1. submit_user_message("fix the bug")            [host]
2. run_one_turn()                                [host]
3. on_state_change(Idle, Understanding)         [sink]
4. on_log(Info, "[PERSIST] Restored N messages")
5. on_llm_wait_started()                         [sink]
6. on_llm_response_started()                     [sink]
7. (SSE tokens) on_assistant_delta(…)             [sink, many times]
8. on_llm_request_finished()                     [sink]
9. on_tool_call("execute_bash", {...})           [sink]  # e.g. grep / sed / cat
10. on_tool_result("execute_bash", {...})         [sink]
11. on_tool_call("execute_bash", {...})           [sink]  # e.g. cmake --build
12. request_command_approval("cmake --build")     [sink — blocking]
13. on_tool_result("execute_bash", {...})         [sink]
14. on_state_change(Acting, Done)                [sink]
15. run_one_turn() returns                       [host]
```

### Callback Data Reference

**IMPORTANT: Know which callback receives what data.**

This section documents exactly what data each `AgentSink` callback receives,
in what format, and what it means for your host application.

### Callback Summary

| Callback | Data Format | Purpose |
|----------|-------------|---------|
| `on_assistant_delta` | `text` (string_view) | **Streaming text tokens** — raw text chunks from LLM as they arrive |
| `on_llm_wait_started` | none | **LLM wait begins** — start a "thinking" spinner |
| `on_llm_response_started` | none | **LLM response begins** — first token/chunk arrived |
| `on_llm_request_finished` | none | **LLM request cycle ends** — stop the spinner |
| `on_tool_call` | `name` + `call_id` + `args` (JSON) | **Structured tool input** — the tool the LLM wants to execute |
| `on_tool_progress` | `name` + `call_id` + `progress` (JSON) | **Tool progress updates** — `{stage, percent, message, output_chunk}` |
| `on_tool_result` | `name` + `call_id` + `result` (JSON) | **Structured tool output** — tool execution result |
| `on_turn_requested` | `source` (string) | **Queued library message needs a driving turn** — wake the host scheduler; never resubmit its text |
| `on_background_process_completed` | `process_id` + `result` (JSON) | **Background placeholder reached a terminal state** — update the original pending card/result in place |
| `on_state_change` | `from` + `to` (int enum values) | **State transitions** — agent lifecycle |
| `on_error` | `kind` (enum) + `message` (string) + `will_retry` (bool) | **Structured LLM/API errors** — machine-readable failure channel |
| `on_log` | `level` (enum) + `message` (string) | **Library diagnostics** — NOT LLM output |
| `on_compaction` | `before` + `after` (size_t) | **Context compression stats** |
| `on_bell` | none | **Notification signal** — ring the bell |
| `request_command_approval` | `command` (string) | **Bash approval** — return true/false |
| `on_command_auto_approved` | `command` (string) + `source` (enum) | **Approval-bypass visibility** — command approved by auto-approve or a cache, not by the user |

---

### `on_assistant_delta(text)` — Streaming LLM Text

```cpp
void on_assistant_delta(std::string_view text) noexcept override;
```

**Called when:** LLM sends a text token via SSE streaming.

**Data:**
- `text`: Raw text chunk, typically 1-20 characters
- Called repeatedly as tokens arrive (100s of times per response)
- Empty chunks are possible

**What to do:**
- Accumulate in a buffer and display to user
- Stop any "thinking" spinner/animation when first text arrives
- **DO NOT** parse tool calls from this — use `on_tool_call` instead

**Example SSE events from webui:**
```jsonl
{"event":"assistant_delta","data":"Hello"}
{"event":"assistant_delta","data":"!"}
{"event":"assistant_delta","data":" Let me find that"}
```

---

### LLM Request Lifecycle — Spinner Control

```cpp
void on_llm_wait_started() noexcept override;
void on_llm_response_started() noexcept override;
void on_llm_request_finished() noexcept override;
```

**Called when:** The agent is waiting for, receiving, or finishing an LLM response.

**Purpose:** These three hooks give hosts precise control over a "thinking"
spinner or progress indicator:

| Callback | When it fires | Typical host action |
|----------|---------------|---------------------|
| `on_llm_wait_started()` | The request payload is built and the HTTP request has been dispatched. | **Start** the spinner. |
| `on_llm_response_started()` | The first streaming token/chunk arrived (or the complete body for non-streaming responses). | **Stop** the "waiting" spinner and begin streaming output. |
| `on_llm_request_finished()` | The request/response cycle is complete, including retries, errors, or cancellation. | **Stop** the spinner as a safety net. |

**Relationship to `on_state_change`:** `on_state_change` still fires for every
state transition (Understanding, Planning, Acting, ...), but it also covers
prompt-building work before the network request. The lifecycle hooks above are
tighter: the spinner runs only while the agent is actually waiting for the LLM.

**Threading note:** `on_llm_wait_started` and `on_llm_request_finished` are
called on the agent's worker thread. `on_llm_response_started` may be called
from the HTTP worker thread that receives SSE chunks (just like
`on_assistant_delta`).

**Example:**
```cpp
class MySink : public daedalus::AgentSink {
    Spinner spinner;
public:
    void on_llm_wait_started() noexcept override { spinner.start(); }
    void on_llm_response_started() noexcept override { spinner.stop(); }
    void on_llm_request_finished() noexcept override { spinner.stop(); }
};
```

---

### `on_tool_call(name, call_id, args)` — Tool Execution Request

```cpp
void on_tool_call(std::string_view name,
                  std::string_view call_id,
                  const nlohmann::json& args) noexcept override;
```

**Called when:** LLM wants to execute a tool (before execution).

**Data:**
- `name`: Tool name (e.g., `"execute_bash"`, `"tell_user"`, `"mcp__<server>__<tool>"`)
- `call_id`: OpenAI-style correlation ID (empty string if not provided)
- `args`: Tool arguments as parsed JSON object

**Common tool argument formats:**

#### execute_bash
```json
{
  "name": "execute_bash",
  "call_id": "call_abc123",
  "args": {
    "command": "cmake --build build -j8"
  }
}
```

#### tell_user
```json
{
  "name": "tell_user",
  "call_id": "call_def456",
  "args": {
    "content": "I've analyzed the code and found the issue."
  }
}
```

#### MCP tools
```json
{
  "name": "mcp__filesystem__read_file",
  "call_id": "call_ghi789",
  "args": {
    "path": "/absolute/path/to/file"
  }
}
```

---

### `on_tool_progress(name, call_id, progress)` — Long-Running Tool Progress

```cpp
void on_tool_progress(std::string_view name,
                     std::string_view call_id,
                     const nlohmann::json& progress) noexcept override;
```

**Called when:** A long-running tool emits progress updates (between call and result).

**Data:**
```text
{
  "stage": "starting" | "executing" | "output" | "finalizing" | "done",
  "percent": 0-100,           // optional, for progress bars
  "message": "human-readable", // optional, e.g., "Compiling..."
  "output_chunk": "..."        // optional, live sanitised output (stage "output")
}
```

**Live output streaming (`stage: "output"`):** `execute_bash` (and potentially
other long-running tools) streams stdout/stderr while the command runs. Each
`output_chunk` has already been sanitised — TTY control sequences stripped,
UTF-8 and ANSI SGR colour codes preserved — so it is safe to print straight
to a terminal. Chunks are produced by `SanitizedOutputStream`
(`src/tools/SanitizedOutputStream.h`), which sanitises incrementally: **the
concatenation of all `output_chunk` values for a call is byte-identical to
the sanitised full output**, for any chunk split. A chunk boundary can never
split an ANSI escape sequence, a multi-byte UTF-8 character, or a CR/LF
pair, so hosts should simply concatenate/print chunks in order — no
reassembly logic is needed. The complete (also sanitised) output still
arrives in `on_tool_result`, so hosts that print chunks live may want to
elide the `output` field from the final result display to avoid showing it
twice (the CLI demo's `ConsoleAgentSink` does exactly this).

**Example (execute_bash during build):**
```json
{
  "name": "execute_bash",
  "call_id": "call_xyz",
  "progress": {
    "stage": "executing",
    "percent": 45,
    "message": "Building target: daedalus-cli"
  }
}
```

---

### `on_tool_result(name, call_id, result)` — Tool Execution Result

```cpp
void on_tool_result(std::string_view name,
                   std::string_view call_id,
                   const nlohmann::json& result) noexcept override;
```

**Called when:** Tool execution completes (success or failure).

**Common result formats by tool type:**

#### execute_bash — Success
```json
{
  "name": "execute_bash",
  "call_id": "call_abc",
  "result": {
    "status": "success",
    "command": "ls -la",
    "output": "total 12\ndrwxr-xr-x  4 user user 4096 Jul 18 08:00 .\ndrwxr-xr-x  2 user user 4096 Jul 18 08:00 src",
    "exit_code": 0
  }
}
```

#### execute_bash — Error (non-zero exit)
```json
{
  "name": "execute_bash",
  "call_id": "call_abc",
  "result": {
    "status": "error",
    "message": "Command failed with exit code 1",
    "command": "cmake --build build",
    "output": "CMake Error: ...\nmake: *** [Makefile:123: all] Error 1",
    "exit_code": 1
  }
}
```

#### execute_bash — Background process started
```json
{
  "name": "execute_bash",
  "call_id": "call_server",
  "result": {
    "status": "background",
    "process_id": "bg_1",
    "pid": 12345,
    "command": "python3 -m http.server 8000",
    "detached": false,
    "message": "Background process started. The current turn may finish normally. Completion updates this original tool result and wakes the agent later. Use action=poll only for intermediate output."
  }
}
```

#### tell_user
```json
{
  "name": "tell_user",
  "call_id": "call_def",
  "result": {
    "status": "success",
    "tool_name": "tell_user",
    "message": "User told"
  }
}
```

#### MCP tools
```json
{
  "name": "mcp__filesystem__read_file",
  "result": {
    "status": "success",
    "server": "filesystem",
    "tool": "read_file",
    "result": "... parsed JSON or string result ..."
  }
}
```

#### stop (agent finished)
```json
{
  "name": "stop",
  "result": {
    "status": "success",
    "message": "stop",
    "summary": "Fixed the memory leak in src/core/logger.cpp by adding proper cleanup."
  }
}
```

#### Error result (any tool)
```json
{
  "name": "some_tool",
  "result": {
    "status": "error",
    "message": "Error description here"
  }
}
```

---

### `on_state_change(from, to)` — Agent State Transition

```cpp
void on_state_change(int from, int to) noexcept override;
```

**Called when:** Agent transitions between states.

**Data:**
- `from`: Previous state (integer enum value)
- `to`: New state (integer enum value)

**State values:**
```cpp
enum class AgentState : std::uint8_t {
    Idle = 0,             // Constructed, no work in flight
    Understanding = 1,    // ANALYSE phase
    Planning = 2,         // PLANNING phase
    Acting = 3,           // ACT phase (tools, edits)
    Verifying = 4,        // BUILD_TEST phase
    AwaitingApproval = 5, // Bash approval in flight
    Compressing = 6,      // Context compression in progress
    Done = 7,             // Agent emitted stop() cleanly
    Cancelled = 8,        // Cancelled by host
    Error = 9             // Unrecoverable error
};
```

**Helper to get state name:**
```cpp
daedalus::to_string(static_cast<daedalus::AgentState>(to))
// Returns: "Idle", "Understanding", "Planning", "Acting", etc.
```

**Typical sequence:**
```
on_state_change(0, 1)   // Idle -> Understanding
on_state_change(1, 2)   // Understanding -> Planning
on_state_change(2, 3)   // Planning -> Acting
on_state_change(3, 8)   // Acting -> Done
```

**CLI behavior:** The CLI demo now uses the LLM lifecycle hooks
(`on_llm_wait_started` / `on_llm_response_started` /
`on_llm_request_finished`) to show the spinner only while the agent is
actually waiting for the LLM. `on_state_change` is still useful for updating
the spinner's label ("Planning...", "Acting...", etc.).

---

### `on_error(kind, message, will_retry)` — Structured LLM/API Errors

```cpp
void on_error(daedalus::ErrorKind kind,
              std::string_view message,
              bool will_retry) noexcept override;
```

**Called when:** any LLM/API error occurs — HTTP failures (401, 429, 4xx,
5xx), transport errors, timeouts, malformed provider responses, structured
`{"error": ...}` payloads from the provider, and library-side request
failures (payload serialization/validation).

**Data:**
- `kind`: `daedalus::ErrorKind` — machine-readable classification:
  `Network`, `Timeout`, `RateLimited`, `Auth`, `ClientError`,
  `ServerError`, `Parse`, `ApiError`, `Internal`, `Unknown`.
- `message`: human-readable detail. For provider error objects this is the
  **full** provider message (unlike the copy injected into the
  conversation, which is truncated).
- `will_retry`: `true` if the library will attempt the request again
  (transient failure, backoff in progress); `false` if the failure is
  terminal for this turn.

**Why it exists:** `on_log` is free-form diagnostics — parseable only by
string matching. `on_error` lets the host *act*: show an error banner,
back off, switch model, or abort the session.

**IMPORTANT — terminal failures end as `AgentState::Done`:** the internal
state machine has no error state, so a turn whose LLM request ultimately
failed still finishes with `on_state_change(..., Done)`. A host that needs
to know whether a turn failed MUST track `on_error` (e.g. set a flag when
`will_retry == false` fires and check it when the turn ends).

**Default:** forwards to `on_log(LogLevel::Error, message)`, so hosts
written before `on_error` existed see identical output and only need to
override it when they want the structured form.

**File logging:** every `on_error` event is also written unconditionally to
the project log file via the internal Logger, regardless of whether (or how)
the host overrides the sink.

**Threading:** may fire on the HTTP worker thread (same rule as
`on_assistant_delta`) as well as the agent worker thread — marshal to the
UI thread if your framework requires it.

---

### `on_log(level, message)` — Library Diagnostics

```cpp
void on_log(daedalus::LogLevel level,
            std::string_view message) noexcept override;
```

**IMPORTANT: This is NOT for LLM data.** It's for library internal
diagnostics only.

**Data:**
- `level`: Severity level (see below)
- `message`: Human-readable diagnostic string

**LogLevel values:**
```cpp
enum class LogLevel : std::uint8_t {
    Trace,  // Very verbose — internal state machine transitions
    Debug,  // Diagnostic for library developers
    Info,   // High-level events (session restore, system prompt, etc.)
    Warn,   // Recoverable issues (MCP server down, retry, etc.)
    Error,  // Network failures, parse errors, tool errors
    Fatal   // Never seen — agent transitions to Error state instead
};
```

**Common log messages:**

| LogMessage | Level | Meaning |
|------------|-------|---------|
| `"[PERSIST] Restored N messages"` | Info | Session loaded from disk |
| `"[PERSIST] Saved N messages"` | Info | Session saved to disk |
| `"[SYSTEM_PROMPT] Merged project override: ..."` | Info | Project system prompt loaded |
| `"[MCP] WARNING: tool schemas consume ~N tokens..."` | Warn | Large MCP schemas detected |
| `"Waiting 2 seconds before retry..."` | Info | Retry backoff |
| `"[MEMORY] Conversation history wiped"` | Info | Memory cleared |
| `"Tool execute_bash failed: exit code 1"` | Error | Tool execution error |
| `"[COMPACT] 5000 -> 3000 tokens"` | Info | Context compression completed |

**What to do:**
- Route to your log window, file, or console
- `Error` level from tool results is pre-formatted with the tool's
  output (exit codes, command output, etc.)
- This is NOT the place to display LLM responses — use `on_assistant_delta`

---

### `on_compaction(before, after)` — Context Compression Event

```cpp
void on_compaction(std::size_t before, std::size_t after) noexcept;
```

**Called when:** Context was compressed to fit within token budget.

This also fires when compression's last-resort fallback ran: if the
summary LLM call fails on all attempts, daedalus deletes the oldest
the configured safe prefix anyway (to keep the next API call inside the context
window) and reports the reduction through `on_compaction` — the context
changed even though no summary was produced. Hosts should treat the
callback as "the context was reduced", not "a summary was generated".

**Data:**
- `before`: Local history token estimate before compression
- `after`: Local history token estimate after compression

Both values come from `Messages::estimate_tokens()`. They are directly
comparable, but are not provider-reported usage counts.

**Example:**
```
on_compaction(8000, 4200)
// Context was compressed from 8000 tokens down to 4200 tokens
```

**Triggering compression from the host:** compression runs automatically
at the 90%-of-context threshold, but hosts can also trigger it directly:

```cpp
agent.compress_context();
```

Thread-safe, with two modes depending on agent activity:

- **Idle (no turn running):** compression happens immediately —
  synchronously on the caller's thread, and `on_compaction()` fires from
  that thread. If there is nothing to compress yet (empty/tiny history),
  the request carries over to the next turn's first cycle.
- **Busy (turn running):** the request is deferred to the end of the
  current agent cycle — the same checkpoint as the automatic threshold
  trigger — so in-flight tool calls are never interrupted. The request
  is honored even if the turn ends up cancelled.

The agent itself can also trigger compression through the model-facing
`compress_context` tool (§COMPRESS-TOOL): the tool result sets the same
deferred flag, so all three triggers (agent tool, host API, 90%
threshold) share the cycle-boundary checkpoint. No host wiring is
required — the tool is registered by default.

---

### `on_bell()` — Notification Signal

```cpp
void on_bell() noexcept;
```

**Called when:** Agent wants to notify the user (terminal bell, sound, etc.).

**What to do:**
- CLI: Print `\a` or ring terminal bell
- Web: Play a notification sound
- GUI: Flash window or show notification

---

### `request_command_approval(command)` — Bash Approval

```cpp
bool request_command_approval(std::string_view command);
```

**Called when:** `execute_bash` tool is invoked and `auto_approve` is false.

**Data:**
- `command`: The bash command string

**Returns:**
- `true`: Allow the command to execute
- `false`: Deny the command (`execute_bash` returns an error result to the LLM)

**Throws:** Can throw to abort the current turn.

**Blocking:** This callback runs on the agent's worker thread and blocks the
agent until the host returns. Interactive hosts should prompt the user;
headless hosts can implement a policy (allow-list, deny-list, always-deny,
etc.).

**Security pre-checks:** Before this callback is invoked, `BashTool` already
rejects privilege escalation (`sudo`, `su -`, ...), dangerous patterns
(`rm -rf /`, fork bombs, ...), and standalone background operators (`&`).
The sink is responsible for the final user/policy approval.

**Session/persisted approvals:** Approved commands are remembered in an
in-memory session cache (and can be persisted to
`<project>/.daedalus/daedalus[-<name>]/approvals.json`); future matching
commands bypass the sink. The sink only sees commands that are not already
approved. Hosts can manage this: `Agent::clear_session_approvals()`,
`Agent::clear_persisted_approvals()`, and
`Agent::set_remember_approvals(false)` ("ask every time" semantics).
Whenever a command is approved by a cache instead of this callback, the
sink is notified via `on_command_auto_approved(command, source)`.

**Auto-approve:** `AgentConfig::auto_approve` is `std::optional<bool>`.
When set, it is **authoritative** — `true` skips this callback entirely,
`false` forces prompts even if the SettingsStore row says `true`. When
unset, the effective value falls back to
`SettingsStore::get_auto_approve()` (legacy behaviour). Hosts can also
toggle it at runtime via `Agent::set_auto_approve(bool)`. When a command
is auto-approved this way, the sink receives
`on_command_auto_approved(command, ApprovalSource::AutoApprove)`.

---

### `on_command_auto_approved(command, source)` — Bypass Visibility

```cpp
virtual void on_command_auto_approved(std::string_view command,
                                      daedalus::ApprovalSource source) noexcept;
```

**Called when:** a command was approved **without** calling
`request_command_approval()` — via auto-approve mode
(`ApprovalSource::AutoApprove`), the in-memory session cache
(`ApprovalSource::SessionCache`), or the persisted approvals.json cache
(`ApprovalSource::PersistedCache`). Purely informational: the command runs
regardless. Default: no-op. Override to render or audit the bypass.

---

### Event Sequence (Typical Interactive Turn)

```
1. submit_user_message("fix the bug")           [host]
2. run_one_turn()                               [host]
3. on_state_change(Idle, Understanding)         [sink]
4. on_log(Info, "[PERSIST] Restored 42 messages")
5. on_llm_wait_started()                         [sink]
6. on_llm_response_started()                     [sink]
7. (SSE tokens) on_assistant_delta("I'm analyzing...")  [sink, many times]
8. on_llm_request_finished()                     [sink]
9. on_state_change(Understanding, Planning)     [sink]
10. on_tool_call("execute_bash", "call_1", {...})  [sink]  # e.g. grep / sed
11. on_tool_result("execute_bash", "call_1", {...}) [sink]
12. on_state_change(Planning, Acting)            [sink]
13. on_tool_call("execute_bash", "call_2", {...}) [sink]  # e.g. cmake --build
14. request_command_approval("cmake --build .")  [sink — blocking]
15. on_tool_result("execute_bash", "call_2", {...}) [sink]
16. on_state_change(Acting, Done)                [sink]
17. run_one_turn() returns                       [host]
```

---

### Threading Notes

All sink methods are called on the **agent's worker thread**. Marshal to
your UI thread as needed:

**GTK4:**
```cpp
void on_assistant_delta(std::string_view t) noexcept override {
    g_idle_add(+[](gpointer data) -> gboolean {
        auto* s = static_cast<std::string*>(data);
        gtk_label_set_text(label_, gtk_label_get_text(label_) + *s);
        delete s;
        return G_SOURCE_REMOVE;
    }, new std::string(t));
}
```

**Web SSE:**
```cpp
void on_assistant_delta(std::string_view t) noexcept override {
    json j = {{"text", std::string(t)}};
    sse_->broadcast("assistant_delta", j.dump());
}
```

All sink methods are `noexcept` **except** the two `request_*` methods —
throwing from those aborts the current turn.

**Order guarantee**: within a single turn, sink calls are **strictly
ordered** on the same thread. Multiple Agents are independently in-order.

### Settings, memory, MCP paths

> **v0.4.0+:** daedalus no longer reads `settings.json` at runtime —
> the SQLite-backed `daedalus::SettingsStore` is the single source of
> truth. The `AgentConfig` `daedalus_home` field points the Agent at
> the store directory (`$XDG_DATA_HOME/daedalus/daedalus.db` by
> default). The legacy `cfg.settings_path` /
> `cfg.mcp_servers_path` / `cfg.mcp_env_path` / `cfg.memory_dir`
> fields have been removed — see `docs/settings.md` for the new API.

The same priority applies to the `daedalus_home` field. Use
`$DAEDALUS_HOME` for tests / CI / shared configs; use
`AgentConfig::daedalus_home` when the path is host-specific.

```cpp
// Normal host: settings live under $XDG_DATA_HOME/daedalus
daedalus::AgentConfig cfg;
cfg.daedalus_home = daedalus::Paths::global().user_root();

// Isolated test: settings live under /tmp/test-daedalus/
daedalus::AgentConfig cfg;
cfg.project_root  = "/tmp/test-daedalus/project";
cfg.daedalus_home = "/tmp/test-daedalus";   // SettingsStore will look here
```

#### `cfg.daedalus_home` — per-Agent config directory (§Phase 8.5)

If you want a single Agent to have its own isolated
settings/skills/memory directory — set `cfg.daedalus_home`. The Agent
hands this path to `SettingsStore::for_home()` and gets a private
DB without env-var gymnastics.

```cpp
// Two Agents in one process, each with its own config:
daedalus::AgentConfig cfg_a;
cfg_a.daedalus_home = "/tmp/agent-a/.daedalus";

daedalus::AgentConfig cfg_b;
cfg_b.daedalus_home = "/tmp/agent-b/.daedalus";

// Agent A reads /tmp/agent-a/.daedalus/daedalus.db
// Agent B reads /tmp/agent-b/.daedalus/daedalus.db
// They don't see each other's settings, MCP, or memory.
daedalus::Agent agent_a(std::move(cfg_a), sink_a);
daedalus::Agent agent_b(std::move(cfg_b), sink_b);
```

Resolution priority (highest first):

| Priority | Source | Used for |
|----------|--------|----------|
| 1 | `cfg.daedalus_home` | Explicit per-Agent override |
| 2 | `$DAEDALUS_HOME` env var | Global override (CI / testing / shared) |
| 3 | `$XDG_DATA_HOME/daedalus` (or `$HOME/.daedalus` legacy) | Per-user default |

Two Agents in one process can have entirely separate configurations
without using environment variables.

#### `cfg.agent_name` — per-Agent runtime-state namespace (§Phase 8.8)

If you want two Agents in the **same project** to have isolated
runtime state — separate `messages.json` and `memory/memory.json` so they
don't trample each other — set `cfg.agent_name` on each. Empty
(default) means the default namespace. Non-empty values namespace the
data folder under a single `.daedalus/` base:

| `cfg.agent_name` | Data lives at |
|------------------|---------------|
| `""` (default)   | `<project_root>/.daedalus/daedalus/` |
| `"bob"`          | `<project_root>/.daedalus/daedalus-bob/` |
| `"agent_007"`    | `<project_root>/.daedalus/daedalus-agent_007/` |

```cpp
// Two agents, same project, no collision:
daedalus::AgentConfig cfg_a;
cfg_a.project_root = "/work/myproject";
cfg_a.agent_name   = "alice";   // uses /work/myproject/.daedalus/daedalus-alice/

daedalus::AgentConfig cfg_b;
cfg_b.project_root = "/work/myproject";
cfg_b.agent_name   = "bob";     // uses /work/myproject/.daedalus/daedalus-bob/

// Distinct agent names give each instance its own messages.json.
// Leave runtime state under .daedalus/ under the library's control.
daedalus::Agent agent_a(std::move(cfg_a), sink_a);
daedalus::Agent agent_b(std::move(cfg_b), sink_b);
```

Validation (enforced by `Agent::initialize()`):

- Empty string is allowed (backward-compat default).
- 1–64 chars, must match `[A-Za-z0-9_.-]+`.
- Must NOT start with `.` (hidden dir / `..` escape).
- Must NOT start with `-` (looks like a CLI flag).
- Must NOT contain `/`, `\`, whitespace, NUL, or other punctuation.

A bad name throws `std::invalid_argument` from
`Agent::initialize()` with a clear message — no silent
filesystem write happens.

**Orthogonal to `daedalus_home`** (Phase 8.5): `daedalus_home` is
the *config-source* axis (the `SettingsStore` DB, MCP servers, skills).
`agent_name` is the *runtime-state* axis (`messages.json`,
`memory/memory.json` inside the project). They don't combine into one
path.

Namespaced: `messages.json`, `memory/memory.json`, todos, and scheduled-task files.
NOT namespaced (project-shared): `skills/`.
The `SettingsStore` DB path is governed by `daedalus_home` (Phase
8.5), not by `agent_name` — a "bob" agent reads the same DB as
any other agent in the project.

Helper:
```cpp
bool daedalus::is_valid_agent_name(std::string_view name);
fs::path daedalus::resolve_agent_dir(const fs::path& project_root,
                                    std::string_view agent_name);
```

| Cancel | `agent.cancel()` or pass `std::stop_token` into `run_one_turn` | Idempotent. Instant for in-flight API requests **and** for a synchronous `execute_bash` run — the tool's process group is killed immediately rather than waiting out its timeout. |
| Tear down | `agent.shutdown()` | Idempotent. Called by dtor. |

## Configuration

`daedalus::AgentConfig` is the single config the host fills in. See
[`include/daedalus/types/AgentConfig.h`](../include/daedalus/types/AgentConfig.h)
for the full field list. The most-used fields:

| Field | Purpose |
|-------|---------|
| `project_root` | Working directory. The agent reads and writes under this. |
| `daedalus_home` | Base directory for the SQLite settings store (and any per-Agent data). |
| `model_name` | Looked up in `SettingsStore` → model references provider → host / key / endpoint / model id. |
| `api_key`, `api_host`, `chat_endpoint` | Optional overrides (skip settings lookup entirely). |
| `auto_approve` | `std::optional<bool>`. Set: authoritative — `true` skips `request_command_approval`, `false` forces prompts (store ignored). Unset: legacy fallback to `SettingsStore::get_auto_approve()`. Runtime toggle: `Agent::set_auto_approve()`. |
| `max_agent_iterations` | Hard cap for each worker/verifier inner loop. The agent stops when this is reached. |
| `verification_enabled` | Default `false`. Opt in to a worker → verifier double loop over one shared transcript and the same model/tools. The verifier must issue exactly `VERDICT: APPROVED`; corrections return to the worker, and premature worker `Done` is suppressed. Runtime toggle between outer turns: `Agent::set_verification_enabled()`. MonkeyByte and Icarus persist their shared host preference as `verification_enabled`, also defaulting it to off. |
| `max_verification_rounds` | Default `3`; values below `1` are treated as `1`. An initial worker pass plus its first verification is round 1. Exhaustion ends with an error, never implicit approval. |
| `verification_prompt` | Optional host override for the verifier's role instructions. The exact-verdict protocol is always appended. Role text rides in the transient trailing system message, leaving the persistent base prompt/cache prefix stable. |
| `memory_enabled` / `clear_memory` | Toggle persistence. |
| `session_id` | Opaque correlation id (logged, surfaced to sinks). |
| `system_prompt` | Override the role the agent plays. See [`docs/agent_system_prompts.md`](./agent_system_prompts.md) — the library appends 9 more sections (tool defs, MCP status, skills, memory, context stats, and the two **always-on** `# State Machine` + `# Reserved Agent Directories` blocks) below your text. |
| `user_agent` | HTTP `User-Agent` sent on LLM API requests. Empty = library default (`daedalus/1.0`). Hosts should set this to identify themselves to the provider, e.g. `icarus/1.2.0`. |
| `stream` | `true` (default): SSE streaming — assistant text arrives token-by-token via `on_assistant_delta` (requires an SSE-capable sink). `false`: buffered — full reply arrives in one chunk. |
| `temperature` | Sampling temperature. See "Temperature priority chain" below. |
| `thinking_level` | `daedalus::ThinkingLevel` (`Default`/`None`/`Low`/`High`/`Max`). `Default` (the default) sends nothing. Support is per-model — Kimi K3/K3.1 Pro IDs (including Highspeed) accept `Low`/`High`/`Max`, `kimi-k2.5`/`k2.6` and `MiniMax-M3` accept `None`; everything else ignores the setting. Query `Agent::supported_thinking_levels()` to build a per-model picker; change it mid-session with `Agent::set_thinking_level()` (applies from the next request, no agent rebuild). See [`docs/provider-plugins.md`](./provider-plugins.md#thinking-levels-thinkinglevel-2026-08). |
| `mcp_enabled` | `true` (default): load MCP servers from `SettingsStore::list_mcp_servers()` (or legacy JSON). `false`: skip MCP entirely (no servers spawned, no MCP tools registered, no `# Active MCP Servers` block). |
| `mcp_servers_disabled` | Per-server gate. Set of server names (matching the `name` column in the `mcp_servers` table) that the host has disabled. Empty = all enabled. Disabled servers never spawn, never enter the tool registry, and don't appear in the system prompt. See "Per-server MCP gate" below. |
| `skills_dirs` | Directories to scan for `SKILL.md` files. Default empty = no skills. |
| `skills` | Names to pre-activate. Loaded from any dir in `skills_dirs`. |
| `skills_disabled` | Per-skill gate. Set of skill names (matching `metadata.name`) that the host has disabled. Empty = all enabled. Disabled skills don't appear in the catalog, can't be pre-activated, and `load_skill <name>` fails at runtime. See "Per-skill gate" below. |
| `tools_disabled` | Per-tool gate. Set of tool names that the host has disabled at construction time. Empty = all enabled. Disabled tools are hidden from the LLM and rejected if invoked. See "Runtime enable/disable" below. |

If `model_name` is empty *and* there are no explicit `api_key` + `api_host`,
`initialize()` skips creating the internal `LLMClient`. This is the
"smoke-test" mode: the agent constructs, accepts messages, and reports
`Error` when asked to act. Useful for hosts that just want to verify
their wiring without burning API quota.

### Provider / Model Configuration

Endpoint and credential information is stored in `ProviderConfig`;
`ModelConfig` only references the provider by name. This lets several
models share one set of provider credentials.

```cpp
auto& store = daedalus::SettingsStore::instance();

store.upsert_provider(daedalus::ProviderConfig{
    .name               = "minimax",
    .host               = "https://api.minimax.chat",
    .api_key            = "YOUR_API_KEY",
    .chat_endpoint      = "/v1/chat/completions",
    .discovery_endpoint = "/v1/models",
});

store.upsert_model(daedalus::ModelConfig{
    .name      = "minimax-m3",
    .provider  = "minimax",
    .model_id  = "MiniMax-M3",
});
```

### Provider plugins (§ProviderPlugins)

Provider-specific behavior (endpoints, request quirks, model tables,
SSE dialects, error types) is encapsulated in `ProviderPlugin`
implementations resolved through `daedalus::ProviderRegistry`. The
`plugin` column on a provider row pins one explicitly; empty means
auto-detect from the provider name/host. Built-ins: `openai-compatible`
(default), `minimax`, `moonshot`, `lmstudio`.

```cpp
#include <daedalus/ProviderRegistry.h>

// Which plugin handles a provider row?
auto p = daedalus::ProviderRegistry::resolve("MiniMax", "https://api.minimax.io");

// Teach the library a new provider without forking it:
daedalus::ProviderRegistry::register_plugin(std::make_shared<MyPlugin>());

// The plugin active for a running session:
std::string name = agent.active_provider_plugin();
```

See `docs/provider-plugins.md` for the full hook contract and a
custom-plugin walkthrough.

### Streaming vs buffered responses (§Phase 9.8)

The `stream` field controls how the assistant's reply is delivered:

- **`stream = true` (default)**: The MiniMax API returns SSE
  (`data: {...delta...}` per token). Each token fires `on_assistant_delta`
  on the sink.  Hosts with an SSE-capable sink (daedalus-webui, CLI demo)
  show the reply appearing word-by-word in real time.

- **`stream = false`**: The MiniMax API returns a buffered JSON response.
  The full reply arrives in one `on_done` call.  Use this for hosts that
  do not support progressive rendering (test fixtures, deterministic-replay
  tools, embedded agents that wrap their own batching).

```cpp
// Streaming (default — webui, CLI demo)
daedalus::AgentConfig cfg;
cfg.stream = true;  // default; can be omitted

// Buffered (off-switch — test fixtures, embedded batch tools)
daedalus::AgentConfig cfg;
cfg.stream = false;
```

Both modes produce identical final text; only the delivery cadence differs.
The off-switch path has the same token-count, tool-call, and error
handling behaviour as the streaming path.

### Per-server MCP gate (§Phase 15)

`cfg.mcp_servers_disabled` is a `std::set<std::string>` of server
names (matching names in the SettingsStore registry / `servers.json` fallback). The disabled set
filters at three layers:

1. **`McpServerManager::load_from_store()`** (or `load_config()`) drops
   disabled entries from `configs_`, so the spawn step never even sees
   them.
2. **`list_connected_servers()` / `get_all_tools()`** filter at the
   output boundary — defense-in-depth if `set_disabled_servers()` is
   called after `load_config()` (e.g., reload at runtime).
3. **`build_system_instruction()`** therefore never sees a disabled
   server in the `# Active MCP Servers` block or in the tool JSON
   schema.

```cpp
daedalus::AgentConfig cfg;
// Default: load every server from the SettingsStore registry.
cfg.mcp_enabled             = true;

// We want MCP enabled, but not the (costly) web-search server.
cfg.mcp_servers_disabled    = { "minimax-web-search", "minimax-wiki" };
```

If `cfg.mcp_enabled = false`, `mcp_servers_disabled` is irrelevant —
no servers spawn at all. The two switches are complementary, not
overlapping.

If a name in `mcp_servers_disabled` doesn't match any key in
`servers.json`, `Agent::initialize()` does NOT throw — it's
silently ignored (configuration may be reloaded later and the name may appear). Hosts that want strict validation can call
`mcp_manager->list_configured_servers()` after construction and
warn on missing names.

### Per-skill gate (§Phase 15)

`cfg.skills_disabled` is a `std::set<std::string>` of skill names
(matching `metadata.name` from the YAML frontmatter in
`SKILL.md`). Same three-layer pattern:

1. **`SkillManager::get_visible_cached_skills()`** excludes disabled
   entries from the catalog the agent sees.
2. **`SkillManager::get_visible_active_skills()`** excludes disabled
   entries even if they were previously activated (i.e., disabling
   at runtime removes the skill mid-session).
3. **`SkillManager::activate_skill()`** refuses disabled entries.
   The `load_skill` tool surfaces this as:
   ```
   {"error":"skill 'firefox' is disabled by host config"}
   ```

```cpp
daedalus::AgentConfig cfg;
cfg.skills_dirs = { daedalus::Paths::global().global_skills_dir() }; // discover
cfg.skills      = { "memory-leak" };                                // pre-activate
cfg.skills_disabled = { "firefox" };                                 // but not this one
```

Empty `skills_disabled` (default) is fully backward-compatible —
all discovered skills are visible.

### Runtime enable/disable (§Phase 16)

In addition to the construction-time disabled sets above, the public API
lets you toggle skills, MCP servers, and tools on/off after
`Agent::initialize()`:

```cpp
// Skills
agent.set_skill_enabled("firefox", false);
agent.set_skill_enabled("firefox", true);

// MCP servers
agent.set_mcp_server_enabled("untrusted-server", false);
agent.set_mcp_server_enabled("untrusted-server", true);

// Individual tools
agent.set_tool_enabled("execute_bash", false);
agent.set_tool_enabled("execute_bash", true);
```

Each category has matching query helpers:

```cpp
bool ok = agent.is_skill_enabled("firefox");
auto disabled_skills = agent.disabled_skills();
auto disabled_servers = agent.disabled_mcp_servers();
auto disabled_tools = agent.disabled_tools();
```

The toggle state is scoped to the `Agent` instance.  Disabled entries are
removed from the LLM-visible tool/skill catalog, disabled MCP servers are
disconnected, and direct `Agent::execute_tool()` calls for a disabled tool
return an error.

### Per-project `system_prompt.txt` override (§Phase 14.7 Q2)

If `<project_root>/.daedalus/daedalus/system_prompt.txt` exists,
`Agent::initialize()` reads it and **appends** it to `cfg.system_prompt`
(or uses it as-is when `cfg.system_prompt` is empty). Demo's text is the
base; project text is concatenated after with a blank-line separator.

```
$XDG_DATA_HOME/daedalus/                          ← user config & settings (v0.4.0+)
└── daedalus.db                                  ← SettingsStore (SQLite)

<project_root>/                                  ← runtime state
└── .daedalus/
    └── daedalus[-<agent_name>]/
        ├── messages.json
        ├── memory/memory.json
        ├── todos.json
        ├── scheduled_tasks.json
        └── system_prompt.txt      ← (NEW) merged into cfg.system_prompt
```

Use this to ship **project-local** rules that should apply to every
Agent in the project, regardless of which demo or host is driving it:

```text
# <project_root>/.daedalus/daedalus/system_prompt.txt
This project uses Python 3.12 + uv. Always run `uv run pytest` instead of
plain `pytest`. Use the `ruff` formatter, never black. Database migrations
live in `db/migrations/` and must be applied in alphabetical order.
```

The library emits a `[SYSTEM_PROMPT]` [INFO] log line when the merge
happens so hosts can audit what got injected. Missing file, missing
`.daedalus/daedalus/` dir, or empty file → silent no-op (no warning, no
error).

### Temperature priority chain (§Phase 8.7)

The sampling temperature sent on every LLM request is resolved from a
3-level chain (highest priority first):

1. **`cfg.temperature >= 0.0`** — explicit session override. Hosts set
   this in their `AgentConfig`. Use it to bias the model per-session
   (e.g. 0.7 for a creative-writing demo, 0.0 for a strict code review).
2. **Model's value from `SettingsStore`** — set per model entry via
   `SettingsStore::upsert_model({ ..., .temperature = 0.7 })`:
   ```cpp
   store.upsert_model(daedalus::ModelConfig{
       .name        = "minimax-m3",
       .provider    = "minimax",
       .model_id    = "MiniMax-M3",
       .temperature = 0.7,
   });
   store.upsert_model(daedalus::ModelConfig{
       .name        = "minimax-m2.7",
       .provider    = "minimax",
       .model_id    = "MiniMax-M2.7",
       .temperature = 0.0,   // deterministic for code agents
   });
   ```
   Lets one SettingsStore serve multiple use cases: deterministic for
   the code agent, exploratory for the brainstorming demo.
3. **`0.0`** — library default. Deterministic (good for code agents).

The sentinel `cfg.temperature = -1.0` (the default) means "use the
model's value", so hosts that don't care can simply not set it.

```cpp
// Tight code review (deterministic)
daedalus::AgentConfig cfg;
cfg.temperature = 0.0;

// Creative brainstorming session
cfg.temperature = 0.7;

// Use the model's SettingsStore value (default — omit the field)
cfg.temperature = -1.0;
```

`AgentConfig::temperature` is sent both on the main chat request
(`run_agent_cycle`) and on the context-compression summary request
(`call_llm_for_summary`), so summaries follow the same sampling
behaviour as the live conversation. Read back what was actually used
via `agent.active_model().temperature` after `initialize()`.

## State machine

`agent.state()` returns one of:

| State | Meaning |
|-------|---------|
| `Idle` | Constructed, no work in flight. |
| `Understanding` | Analysing the request. |
| `Planning` | Research / strategy. |
| `Acting` | Running tools. |
| `Verifying` | Build / test phase. |
| `AwaitingApproval` | Bash approval in flight (sink blocked). |
| `Compressing` | Context compression in progress. |
| `Done` | Agent emitted `stop()` cleanly. |
| `Cancelled` | Host cancelled (cancel() or stop_token). |
| `Error` | Unrecoverable error. |

> **Removed in v0.4.0:** `AwaitingUser`. The `ask_user` tool and the
> sink-blocking `request_user_input` were removed; the agent has no
> mid-turn user-prompting path. If your host needs to interrupt a
> turn, call `agent.cancel()` and prompt the host's outer loop.

See the **Callback Data Reference** above for the events the sink receives
as the state machine transitions.

## Threading

`Agent` instances are **not thread-safe to share**. Construct one per
session / per UI pane. To drive multiple Agents concurrently, give each
its own thread.

The agent calls ordinary sink methods on its driving thread.
`on_turn_requested()` is the documented exception: it may arrive on the
background-process monitor thread. Hosts that need to marshal events to a
different thread (e.g. GTK4 main loop, web SSE)
should post from inside the sink callback:

```cpp
void on_assistant_delta(std::string_view text) noexcept override {
    g_idle_add(+[](gpointer data) -> gboolean {
        auto* s = static_cast<GtkWidget*>(data);
        // append `s` to your label
        return G_SOURCE_REMOVE;
    }, my_label);
}
```

## Cancellation

`run_one_turn(std::stop_token)` honours the stop token. The token fires
on the calling thread; the agent checks it between API chunks and
between tool calls. `cancel()` is equivalent (and idempotent).

The library does not install ordinary `SIGINT`/`SIGTERM` handlers. Hosts own
those signals and decide how to propagate cancellation to the agent. An
explicit opt-in exception is `Agent::install_crash_handlers()`: it installs
async-signal-safe fatal-crash handlers for `SIGSEGV`, `SIGABRT`, `SIGFPE`, and
`SIGILL`, writes `messages.json.crash`, and re-raises the signal. Pair it with
`uninstall_crash_handlers()` during graceful shutdown. It is never installed
implicitly.

## Wiring your own input source (§Phase 5)

The library is **input-source agnostic**. It never reads from
`std::cin`, never sets terminal raw mode, and never installs ordinary
interrupt/termination signal handlers. Fatal crash handlers are a separate,
explicit opt-in described under **Cancellation**. There are two deliberately distinct ways to feed
input to an agent:

1. **`Agent::submit_user_message(std::string)`** — push text into
   the agent's pending-message queue. The next `run_one_turn()`
   consumes it. Use this from any host (CLI, web, tests,
   background job) that has its own input pipeline.

   Each submit queues one message. At the start of a turn,
   `run_one_turn()` consumes the ENTIRE pending queue and joins messages
   FIFO into one model input (texts blank-line-separated, images
   concatenated, origins retained). Submitting while idle without a
   matching `run_one_turn()` leaves the message pending until the next
   turn; `Agent::pending_count()` reports how many messages are waiting.
   Queue submission, inspection, editing, and cancellation are internally
   synchronized and may be called from any thread; `run_one_turn()` itself
   remains confined to the host's single driving thread.

   With verification enabled, normal input remains in this queue throughout
   the verifier phase; only a worker turn consumes it. Background process
   completion never suspends a turn and uses the
   separate internal steer path and then calls
   `AgentSink::on_turn_requested(source)` on the process-monitor thread.
   Implement that callback to wake your normal scheduler. Call
   `run_one_turn()` on the usual driving thread when idle, or drain the
   pending queue after the active turn. **Never call
   `submit_user_message()` from this callback**: the completion is already
   queued, and resubmitting duplicates it. The callback carries no message
   text; `pending_messages()` is available if the host needs to inspect it.

2. **`Agent::submit_steer_message(text, source)`** — queue host guidance for
   the ACTIVE turn instead of waiting for the next task. Submission is
   thread-safe. The driving thread drains this separate queue only before a
   new model cycle or after a non-terminal cycle has completely returned.
   For an assistant response containing multiple tool calls, this means ALL
   matching tool results are already adjacent in history; a steer is never
   inserted between an individual tool return and the rest of its batch.

   `Agent::pending_steer_count()` reports uninjected messages. A host should
   include it in its turn-shutdown check so a steer submitted just as the
   previous turn ends gets another `run_one_turn()` (an empty normal prompt
   is valid for this steer-only continuation). At the start of that turn the
   steer is consumed before the first request.
   `Agent::clear_steer_messages()` discards uninjected user guidance after
   cancel or failure so it cannot leak into an unrelated later task. Queued
   background completions are retained until their original tool-result
   placeholders have been finalized. Call `initialize()` before submitting a
   steer.

   During the optional verifier phase, interactive steers stay queued for the
   next correction-worker handoff or new worker turn. They never join the
   verifier. `Agent::verifier_active()` lets hosts disable Steer and show
   generic validation activity. `Agent::pending_background_steer_count()`
   distinguishes real background completions from deferred user guidance;
   completions finalize their original tool results at a safe boundary and a
   completion after `Done` starts a fresh worker turn. Verifier assistant text
   is accumulated for verdict parsing but is
   not emitted through `on_assistant_delta()`.

3. **Pending queue management** — hosts can inspect and rewrite the
   NORMAL next-turn queue of not-yet-consumed user messages (e.g. a chat UI that shows
   the user's queued follow-ups and lets them edit or drop them):

   - `Agent::pending_messages()` — snapshot of the queue as
     `std::vector<daedalus::PendingUserMessage>` (`text` + `images`),
     oldest (next to drain) first.
   - `Agent::edit_pending_message(index, new_text, new_images)` —
     replace the text of the queued message at `index`; `new_images`
     defaults to `std::nullopt` (keep attachments), a value replaces
     them (empty vector clears). Returns `false` on out-of-range index.
   - `Agent::remove_pending_message(index)` — drop one queued message;
     returns `false` on out-of-range index.
   - `Agent::clear_pending_messages()` — drop the whole queue.

> **Removed in v0.4.0:** `AgentSink::request_user_input(...)` and the
> `ask_user` tool. The model has no tool-driven user-prompting path. A host
> may either submit the next normal message between `run_one_turn()` calls
> or use the bounded steer-injection path above.

### Example: minimal std::getline host

```cpp
struct StdcinSink : public daedalus::AgentSink {
    void on_log(daedalus::LogLevel, std::string_view msg) noexcept override {
        std::cerr << msg << '\n';
    }
    bool request_command_approval(std::string_view cmd) override {
        std::cout << "\nRun? " << cmd << " [y/n] " << std::flush;
        std::string line; std::getline(std::cin, line);
        return !line.empty() && (line[0] == 'y' || line[0] == 'Y');
    }
};
```

### Example: host with line-editing + history (linenoise)

If your host wants arrow keys, history recall, completion, etc. —
typical of a CLI REPL — bring your own input library. The
daedalus library doesn't ship one. The pattern:

1. Drop a copy of [linenoise](https://github.com/antirez/linenoise)
   (or [linenoise-ng](https://github.com/arangodb/linenoise-ng), or
   [readline](https://tiswww.case.edu/php/chet/readline/rltop.html),
   or your favourite equivalent) into **your host's** source tree.
2. In your host's main loop, call your input library's line-editing
   function and feed the result into `agent.submit_user_message()`
   between `run_one_turn()` calls.
3. On shutdown call your library's history-save function if you want
   persistent history.

The daedalus library doesn't care which input library you use, how
you format the prompt, or whether you support multi-line edit —
those are all host concerns.

## Composition patterns

The library has **one** loop. Patterns like "manager" or "sub-agent"
that used to be flags are now host-side loops driving multiple Agents:

- **Manager**: spawn N Agents with different `system_prompt`s, drive
  them sequentially in the host's loop.
- **Sub-agent**: parent host spawns child Agents (in-process or via
  `Subprocess`) to handle subtasks, then resumes the parent.
- **Multi-pane TUI**: one Agent per pane, all driven by a single
  event loop on the main thread, each Agent on its own worker thread.
- **Web UI**: one Agent per HTTP session; agent events broadcast over SSE.

See `demos/daedalus-cli/` for the canonical interactive host and
`demos/basic/`, `demos/multi-turn/`, `demos/streaming/`, and
`demos/with-mcp/` for smaller embedding examples.
## Opt-in goal execution

Include `<daedalus/GoalRunner.h>` and construct one `daedalus::GoalRunner goals(agent)`
after initializing the agent. Keep it alive while the agent is in use. Serialize
`command()`, `pending()` and `run_one_turn()` on the driver thread. Use the
existing cancellation path from the UI thread. Hosts without a runner retain
the ordinary agent loop.

Pass trusted user commands to `goals.command("/goal create --turns 4 Check the build")`.
It returns an expected JSON snapshot or an error string. Use
`workbench::Goals::describe(*result)` for text. Drive `goals.run_one_turn()`
in place of `agent.run_one_turn()` and schedule one further step at an idle
boundary when `goals.pending()` is true. Give queued user work and steering
priority. Keep the normal verifier and approval policies.

The model can call `create_goal` with a literal `objective` of up to
4,000 Unicode characters and an optional positive `token_budget`. An
unfinished objective prevents creation. `get_goal` reads the current state.
Tool results include `goal`, `remainingTokens` and `completionBudgetReport`.
`update_goal` accepts `complete`, `blocked` or a user-requested `paused`
during chat or an automatic step. Evidence is optional for these decisions.
Completion is the model's assessment. No second model checks it by default.
The next queued objective starts at the successful turn boundary.

An automatic step submits a `trigger:goal` message with current limits.
Only these steps count against the default 20-step limit. Active goals accept
`progress` with evidence during any turn, including creation. The note is
saved immediately and usage is charged once at the turn boundary. Successful work can continue without a progress
call. Three consecutive idle steps or repeated progress reports block
continuation. Editing or resuming resets this counter. A terminal rate
limit leaves the objective `usageLimited`. Other interruptions pause it.
Reopened active records in `goals.json` start paused.

Active chat and automatic steps count uncached input and output tokens
and elapsed time rounded up to seconds. Accounting begins at creation
and stops at the terminal decision. Limits apply at turn boundaries so
the last turn can overshoot. An automatic step with a token budget and
no measured usage stops continuation. See
[goal commands](../../icarus/docs/cli.md#goals) for controls.
