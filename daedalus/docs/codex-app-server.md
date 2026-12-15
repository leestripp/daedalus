# Codex in MonkeyByte and Icarus

MonkeyByte and the Icarus Codex REPL use [AppSession](../../workbench/include/workbench/AppSession.h)
to start a private child and exchange newline-delimited JSON over pipes.
Each conversation has one agent loop.

| Entry point | Child | Owner of tools and model calls |
|---|---|---|
| MonkeyByte with Icarus | `icarus app-server` | Daedalus inside Icarus |
| MonkeyByte with Codex | `codex app-server` | Codex CLI |
| `icarus --engine codex` | `codex app-server` | Codex CLI |

The default Icarus REPL and A2A server run Daedalus directly. Strata stays
on the native route using its OpenAI-compatible chat completions endpoint.
Only Icarus links Daedalus. MonkeyByte uses the independent workbench CLI
client and brokers desktop services over MCP for all three CLI children.

## Getting started

Install the matching Icarus executable beside MonkeyByte or on PATH.
For Codex, make sure the desktop session can find `codex` on PATH and sign
in with `codex login`. Run `icarus --engine codex --model-list` to check
discovery. Select Codex in an idle MonkeyByte panel, choose a model and
ask it to identify the workspace. No separate daemon is needed.

MonkeyByte defaults to Workspace write and honors saved access choices. **Full access** disables the Codex sandbox across workspaces.
Use it only for trusted projects. Commands inherit the desktop user's file,
network and display access and can use sudo if the operating system permits it.
With **Never ask**, commands can run without approval outside the workspace.

The terminal client requests workspace-write. Both rely on Codex for
authentication and sandbox enforcement. Piped terminal input cannot grant
approval. Native provider credentials and auto-approval settings stay
on the Icarus route.

## Session lifecycle

1. Exchange `initialize` and `initialized`. Model discovery uses `model/list`.
2. Start a thread with the workspace as cwd. MonkeyByte saves a Codex
   thread ID per workspace in monkeybyte.db. Before resuming, the client
   reads the thread and checks its workspace. It validates the returned
   identity, working directory and sandbox before accepting input.
3. Send `turn/start`, correlate replies by ID, and consume streamed items
   through `turn/completed`. Route approvals only to the active turn.
   Stop requests use `turn/interrupt`.
4. Clearing a Codex conversation detaches the workspace binding. Codex
   retains its own history. Native transcripts remain in the project's
   `.daedalus/` directory. After a disconnect, inspect the workspace before
   retrying a turn that could have changed files.

See the [Icarus protocol and CLI examples](../../icarus/docs/app-server.md)
and [Codex app-server reference](https://developers.openai.com/codex/app-server/).
The native protocol has its own version and host-tool extensions.
