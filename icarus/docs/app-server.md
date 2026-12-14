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
- thread/start restores the workspace's native Daedalus session. Optional
  settings include thinking, mcp, disabledTools, disabledSkills, systemPrompt,
  source and hostTools. Credentials stay in the local Daedalus settings store.
  Recreate the child to change configuration. Keep only one owner per project.
- turn/start acknowledges an in-progress turn. Consume item/agentMessage/delta,
  item/started, icarus/progress, item/completed, error, icarus/state and
  icarus/stats until turn/completed reports completed, failed or interrupted.
  Startup also emits icarus/catalog. The reader remains active during work.
- turn/steer takes threadId, expectedTurnId and the same input array.
  turn/interrupt takes threadId and turnId. A second concurrent turn is rejected.
- icarus/pending is a wake signal. Send icarus/drain with threadId only.
  Never re-submit the original prompt. A delayed drain can be empty.
  icarus/compress also takes threadId and runs as a separate turn.
- A server frame with both method and id requires a reply. For
  item/commandExecution/requestApproval, ask the user and return
  `{"id":71,"result":{"decision":"decline"}}` with the actual request ID.
  Only an explicit accept authorizes execution. autoApprove defaults to false.
  Icarus can request icarus/hostTool for app_ui_control and web_fetch when
  advertised by the parent. Reply with the tool result object as result.
- EOF cancels work. On unexpected exit check the workspace before retrying.
  Clients must never automatically replay an uncertain command.

## Codex client mode

Install Codex CLI separately, use `codex login` if needed, then run

```sh
icarus --engine codex --model-list
icarus --engine codex /absolute/project
icarus --engine codex --model MODEL_ID --resume THREAD_ID /absolute/project
```

This is a text REPL. It supports Ctrl+C during a turn and /quit or /exit.
It requests workspace-write and on-request approvals. Noninteractive stdin
denies approvals. The native Icarus REPL and A2A server retain their own
commands and policies. See the [Codex integration notes](../../daedalus/docs/codex-app-server.md).
