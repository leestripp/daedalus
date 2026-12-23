# Icarus app server and external engines

Run `icarus app-server` as a private child with piped stdin/stdout. It accepts
one workspace per process. No HTTP listener, A2A flag, shell wrapper or manual
daemon startup is needed. Keep stderr separate. Anyone controlling stdin can
run an agent as the current user. Never expose the stream as a network service.

## Protocol version 1

One JSON object per line. Write a newline and flush after each frame. The
following is a client transcript with example values. Read each response
before using its results. Use the settings key from model/list as model,
the returned thread.id as threadId and turn.id for controls.

```jsonl
{"id":1,"method":"initialize","params":{"clientInfo":{"name":"example","version":"1"}}}
{"method":"initialized","params":{}}
{"id":2,"method":"model/list","params":{}}
{"id":3,"method":"thread/start","params":{"cwd":"/absolute/project","model":"strata-test","autoApprove":false}}
{"id":4,"method":"turn/start","params":{"threadId":"workspace","input":[{"type":"text","text":"Explain this project."}]}}
```

- Match replies by ID. Check initialize.result.protocolVersion. Skip unknown
  notifications. The dialect shares core method names with Codex but is a
  separate, narrower contract.
- `icarus/fork` takes the idle threadId and returns a new `branch` name. It
  copies conversation messages including tool results into a fresh namespace.
  To continue there, open a new server with that branch on `thread/start`.
  Pass the same optional branch to `icarus/history` and `icarus/clear`.
- thread/start restores the workspace's native Daedalus session. Optional
  settings include thinking, mcp, disabledTools, disabledSkills, systemPrompt,
  source and `desktopMcpSocket`. Credentials stay in the local Daedalus settings store.
  Recreate the child to change configuration. Keep only one owner per project.
- turn/start acknowledges an in-progress turn. Consume item/agentMessage/delta,
  item/started, icarus/progress, item/completed, error, icarus/state and
  icarus/stats until turn/completed reports completed, failed or interrupted.
  The server sends icarus/stats before tool calls and at turn end.
  The nullable response_tokens and cache_read fields describe the latest
  model response. A reported zero cache read is distinct from null.
  total_tokens tracks current context occupancy, which may be estimated
  after compaction. max_context_size is the model's configured capacity.
  Startup also emits icarus/catalog. The reader remains active during work.
- turn/steer takes threadId, expectedTurnId and the same input array.
  During verification, guidance waits for the worker’s next safe point.
  turn/interrupt takes threadId and turnId. A second concurrent turn is rejected.
- icarus/pending is a wake signal. Send icarus/drain with threadId only.
  Never re-submit the original prompt. A delayed drain can be empty.
  icarus/compress also takes threadId and runs as a separate turn.
- A server frame with both method and id requires a reply. For
  item/commandExecution/requestApproval, ask the user and return
  `{"id":71,"result":{"decision":"decline"}}` with the actual request ID.
  Only an explicit accept authorizes execution. autoApprove defaults to false.
- MonkeyByte supplies a private socket path. Icarus launches the parent executable
  as a headless stdio MCP relay and registers `monkeybyte` for this session only.
  Check `icarus/catalog` and `mcp_status`. Disabling additional MCP servers
  leaves the desktop server enabled. Native vault, brain and web tools are
  disabled in this mode. Standalone clients can still use the legacy host
  callback protocol. MonkeyByte uses MCP exclusively.
- `model/list` advertises `supportedReasoningEfforts` per model. Omit
  `thinking` for the default. Unsupported levels are rejected.
- EOF cancels work. On unexpected exit check the workspace before retrying.
  Clients must never automatically replay an uncertain command.

## Codex client mode

Install Codex CLI separately, use `codex login` if needed, then run

```sh
icarus --engine codex --model-list
icarus --engine codex /absolute/project
icarus --engine codex --model MODEL_ID --resume THREAD_ID /absolute/project
```

This is a text REPL. It supports Ctrl+C, /quit, /exit and the [shared commands](cli.md#shared-chat-commands).
It requests workspace-write and on-request approvals. Noninteractive stdin
denies approvals. The native Icarus REPL and A2A server retain their own
commands and policies. See the [Codex integration notes](../../daedalus/docs/codex-app-server.md).

## Frontend boundary

Only Icarus links Daedalus. MonkeyByte supplies the workspace and brokers
desktop tools. Before thread/start a short-lived client may call
`icarus/history` or `icarus/clear` with an absolute cwd, or `icarus/discover`
with a local provider name. Keep transcript handling and model HTTP calls
inside Icarus. Codex and Kimi are separate CLI children of MonkeyByte.

## Goal control

Set `liveGoals: true` on `thread/start` to receive the initial `icarus/goals`
snapshot. Native goal tool results publish snapshots during the turn.
Send the `icarus/goals/refresh` notification without an ID to replay the
latest snapshot while the worker is busy. This does not enqueue model work.

After opening a thread, send `icarus/goal` with its `threadId` and a
`command` from the [goal commands](cli.md#goals). Omit the command for
status. The server rejects mismatched threads and busy mutations. Interrupt
a running step with the usual `turn/interrupt` and wait for completion.

```json
{"id":15,"method":"icarus/goal","params":{"threadId":"THREAD","command":"/goal create --turns 3 Run and verify the tests"}}
```

The result contains `goal` (object or null), `queue` (ordered strings),
`history` (newest first) and `goalPending`. A goal includes `objective`,
`status`, `turnsUsed`, `tokensUsed`, `timeUsedSeconds`, `turnLimit`, and
optional `note`, `tokenBudget` and `timeBudget`. On turns with a goal,
`icarus/goals` carries the snapshot under `state` and `turn/completed`
reports `turn.goalPending`. When pending, schedule one `icarus/drain` after
queued user messages. Never resubmit the objective. A successful turn can
leave a blocked, paused, budgetLimited or complete goal. Only a pending
step grants automatic continuation. Clearing native history removes that
branch's goal state too.

The native server also accepts Codex-style `thread/goal/get`,
`thread/goal/set` and `thread/goal/clear` on an idle thread. Supply
`threadId` and, for writes, `origin: "user"`. Set can combine `objective`,
`status` (active or paused) and `tokenBudget` in one atomic change. Omit
the budget to preserve it or send null to remove it. Get and set return
`goal`. Clear returns `cleared`. After using this interface, clients receive
`thread/goal/updated` on set and goal turns, and `thread/goal/cleared` on
clear. Native hosts still drive `icarus/drain` when `goalPending` is true.
Provider rate limits can leave a goal `usageLimited`.
