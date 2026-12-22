# Goals across Daedalus, Icarus and MonkeyByte

## Completed through 1.15.14

MonkeyByte uses Icarus and Codex JSONL children and Kimi Code KAP through
workbench. Desktop MCP, permissions, steering, quotas, compaction, forks,
media, Markdown and interruptible narration shipped. Keep one CLI loop,
workspace isolation, shared XDG settings and separate vault consent.
[Desktop contract](monkeybyte/docs/design.md#cli-agent-plugins) · [Icarus protocol](icarus/docs/app-server.md).
Earlier acceptance notes remain in Git history.

## Implementation and acceptance

- [x] Define one current objective per thread with status, usage, optional budgets, history and ordered follow-ups. Require user actions to replace, resume and clear.
- [x] Daedalus owns durable native state, model progress tools and bounded continuation at idle boundaries. Pause on interruption, restart, errors or lack of progress. Preserve approvals and opt-in verification.
- [x] Expose controls in the Icarus REPL and private app server. Preserve queued user input and steering priority.
- [x] Extend workbench with Codex goal RPCs, change notifications and unsolicited turns. Use Kimi session goal controls and observe native continuation. Verify installed protocol behavior.
- [x] Add MonkeyByte controls, commands, progress, queue management and history. Scope by workspace, engine and branch. Confirm destructive changes. Keep Stop, approvals and narration working.
- [x] Exercise persistence, lifecycle, limits, cancellation, queues, switches and all three transports with isolated fixtures. Verify GTK in a disposable workspace.
- [x] Update docs, clean-build in build/, run full CTest, static analysis and review changes. Keep the current desktop running.

## Verification · 2026-12-22

- Clean superbuild, final rebuild and static analysis passed. Full CTest
  recorded 122 passes and three opt-in live-model skips.
- Isolated GTK tests covered all three CLI drivers and fork resets. Manual
  Xvfb inspection covered the goal window, restored queue and removal dialog.
- Codex CLI 0.177.4 and Kimi Code 2.10.1 used disposable homes and loopback
  model fixtures to verify goal events, completion and queued continuation.
  No live provider credentials were required.
- [User commands](icarus/docs/cli.md#goals) · [Engine differences](monkeybyte/docs/design.md#conversation-goals)
