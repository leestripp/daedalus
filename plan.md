# MonkeyByte CLI migration

2026-12-15 · [Desktop contract](monkeybyte/docs/design.md#cli-agent-plugins) · [Icarus protocol](icarus/docs/app-server.md)

## MonkeyByte Agent Chat media · 2026-12-21

- [x] Use a single movable player per transcript. Leave a still on the previous video and release playback on unbind.
- [x] Render local Markdown images, audio and video in assistant messages with captions, expand/open actions, safe fallback and no autoplay.
- [x] Handle Codex generation, viewed images, MCP and function outputs before tool truncation. Bound cached data, reject unsafe references and avoid duplicate previews.
- [x] Expose show_media through the shared desktop MCP catalogue and dispatcher for Codex, Icarus and Kimi.
- [x] Restore media from retained history and release players when rows recycle.
- [x] Render Codex plan and agent activity updates. Review MCP app UI and experimental realtime audio against the installed protocol and document their separate session requirements.
- [x] Test parsing, events, history, GTK layout and playback. Run the superbuild, CTest and static analysis. Keep the current MonkeyByte host and relay running throughout.

## Desktop MCP improvements

- [x] Selectable workspace, Git, editor, permissions and running version context
- [x] Live buffer metadata, reads, diagnostics and disk/Git diffs
- [x] Layout snapshots, restore, list and independent default lock
- [x] Brain search filters, pagination, project associations, stats, tags, recent, related, links, duplicates, batch reads, revision checks and section patches
- [x] Effective command discovery, structured errors, compact results and truncation metadata
- [x] Stable browser IDs, typed controls, screenshots, waits and interactive snapshots
- [x] Search filters and paging, structured fetch and batch retrieval
- [x] Vault metadata, existence and consent-bound credential use
- [x] Build, test, publish and install both hosts

## Agent panel approvals

- [x] Keep approval choices independent across CLI tools. Icarus uses Ask for
  approval or Auto-approve. Kimi uses KAP manual, YOLO or Auto on new and
  resumed sessions. Codex retains its sandbox and approval selectors.
- [x] Preserve separate MonkeyByte vault consent for all three CLI tools.

## Architecture to preserve

- **MonkeyByte is a CLI frontend. Only Icarus links Daedalus.** Keep
  agent loops, inference, retries, transcript management and local model
  reasoning in the CLI. Never add an embedded fallback to the editor.
- Keep reusable storage, types and process transport in `workbench/`.
  Preserve existing XDG locations, encrypted data and workspace history.
  Older plans for embedding a desktop agent are retired. Git history
  retains the previous plans and their implementation notes.
- Register CLI drivers in `workbench/include/workbench/CliAgents.h`.
  AppSession speaks private JSONL to Icarus and Codex and KAP to Kimi Code.
  The CLI owns login, model discovery, thinking choices and session state.
  Keep cancellation, approvals and history scoped to the originating workspace.
- Icarus serves Strata, LM Studio and Ollama. Keep legacy hosted provider
  rows intact but exclude hosted Kimi from Icarus. Use Kimi Code directly.
- **One MCP server for all three CLIs.** MonkeyByte owns tools, including
  workspace and live document access, browser, Second Brain, web search
  and the vault broker. Publish schemas through the session-only
  `monkeybyte` stdio relay. Never require global MCP registration or an HTTP
  fallback. Keep skills portable in `~/.agents/skills/<name>/SKILL.md`.
- Require fresh user approval for vault metadata and HTTPS checks.
  Never return raw secrets. Full access grants OS-level privileges that
  the MCP broker cannot constrain. Preserve saved Codex settings. New
  profiles use Workspace write and Ask when needed.

## Acceptance checks

- [x] Ask each real CLI to enumerate MonkeyByte tools in a separate
  disposable workspace. All three returned the same 11 names. Icarus
  reported one healthy stdio server with 11 tools through `mcp_status`.
- [x] Read a random marker using `workspace_info`, `editor_open` and
  `editor_selection`. Apply `editor_replace_selection` using the returned
  path, revision and range. Check the new buffer and original disk contents
  independently for each agent. No live credentials were requested via MCP.
- [x] Exercise Strata Qwen3.8 Flash Next through Icarus with Low and High
  effort. The model advertises None, Low and High plus the client default.
- [x] Exercise saved Full access and Never ask with Codex. Retain explicit
  read-only coverage and Kimi per-operation approvals.
- [x] Build from the root in `build/`, run full CTest and static analysis,
  verify the desktop link line and symbols, and check the protected desktop
  process. Keep test windows on isolated displays and workspaces.
- [x] Install matching binaries atomically without closing the active editor.
- [x] Verify shared skill discovery with the same `monkeybyte-api` skill in
  each CLI. All three returned both requested headings and the server name.

The clean superbuild and static analysis passed. CTest reported 121 passes,
three opt-in live tests skipped and zero failures. The installed pair also
passed the isolated desktop test. The original window was left running.
LM Studio and Ollama model discovery passed against a local test endpoint.

## Release checks for future changes

Run `cli_desktop_tests` with the real Icarus binary and deterministic
local SSE, Codex and KAP fixtures. Check model-facing schemas, disabled
tools, workspace containment, stale selections, Kimi replay and vault
denial. Repeat the live inventory and edit checks after CLI upgrades.
Live LM Studio and Ollama inference require their respective servers.

## GUI review

Settings and the chat header share the three CLI choices. Keep the composer
to microphone, input, Steer and Send. Forward slash-prefixed text unchanged.

## Manual context compaction

- [x] Route exact `/compact` through the selected CLI's native compaction API
  rather than submitting it as a user prompt: Icarus `icarus/compress`, Codex
  `thread/compact/start` (verified against the 0.177.4 schema), and Kimi KAP
  `:compact`. Preserve queued-turn behavior and cover all three engines in
  `cli_desktop_tests`. Live Codex and Kimi sessions also completed compaction
  with a completion notice and no command bubble.
- [x] Allow `/compact` immediately after a MonkeyByte restart by starting or
  resuming the saved CLI session before compaction. Regression coverage uses
  restored Kimi history; a live close/reopen test also passed as the first command.
- [x] Keep a prompt submitted immediately after Kimi compaction active until KAP
  publishes that new turn. The prompt acknowledgement can precede the turn while
  the session still reports the completed compaction; waiting for the new ordinal
  prevents an instant false `done`. Regression coverage follows compaction with a
  normal prompt for Kimi and Codex, and the completion notice explains that the
  conversation was summarized and is ready to continue.

## Live Kimi quota refresh

- [x] Refresh `/oauth/usage` at Kimi turn start, once per minute while active,
  and after successful turns and compaction so the status bar does not remain
  stale throughout a long turn. `cli_desktop_tests` verifies a five-hour quota
  change is visible before an active turn ends.

## Kimi app-server migration

Launch a private `kimi web --json --host 127.0.0.1 --port 0`
child. KAP 1.0 provides model discovery, sessions, history, manual decisions,
prompt delivery, progress, steering and cancellation. Keep the ephemeral
bearer in memory and scope MCP to the current window. Never change the
user's global MCP configuration. Only the desktop relay is added to
the private user-level MCP file. Other global Kimi servers are not imported.

- [x] Remove the Kimi ACP adapter, login instructions and fixture.
- [x] Verify live steering, cancellation and model-specific thinking choices
  through MonkeyByte with Kimi Code 2.10.1.
- [x] Verify all 11 MCP names, manual approvals, an unsaved selection edit
  and unchanged disk contents.
- [x] Switch engines, restore the Kimi conversation and confirm the resumed
  model recalls a unique code from the previous turn.
- [x] Run the full build, CTest and static analysis, then verify the installed binary.

The installed pair passed the live steering and resume test at High effort.
The build and repository static analysis passed. CTest reported 121 passes,
three opt-in skips and no failures.
