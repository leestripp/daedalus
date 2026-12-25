# SVG and PDF chat previews · 2026-12-25

- [x] Recognize local SVG and PDF files using chat path, size and signature checks.
- [x] Render SVG and PDF page one asynchronously. Show PDF title, page count and native open action.
- [x] Add a separate SVG action for script-free animation in a built-in browser tab.
- [x] Test live chat, history and invalid files, document dependencies and verify the build.

# OpenCode CLI integration · 2026-12-23

- [x] Verify the released native server API, including steering before the next model call and independent queued sends. Exclude ACP.
- [x] Add a workspace-scoped Workbench driver with private server lifecycle, model discovery, session resume, events, permissions, desktop MCP, cancellation and steering.
- [x] Register OpenCode in MonkeyByte's agent picker and CLI cards with installation and version management.
- [x] Test the driver and UI, document capabilities and limitations, build and run the regression suite.

Verified with OpenCode 1.19.6. A live Muse Ember free session accepted a
correction during execution and answered BLUE instead of RED. A later
request hit the free quota. The local provider fixture confirmed delivery
after a tool result, and the GTK test covered switching, cancellation and
restoration. All 125 tests passed. Install and uninstall verified using
an isolated npm prefix.

Compatibility limits observed in 1.19.6
- The native runner can allow commands without requesting approval.
- The session relay handshake works in the fixture. The real server reported
  MCP connected but omitted its tools in the native model request. Recheck
  the native runner on upstream releases before advertising desktop tools.
- Native model entries that fail before a step starts are excluded. The
  driver consumes text blocks from durable history.

# Contextual ChimpFlow settings · 2026-12-22

- [x] Remove the global save button and reclaim the footer while retaining feedback for other pages.
- [x] Add Save & Reload ChimpFlow below the voice settings. Compare edits against the saved configuration and mark the navigation entry while changes are pending.
- [x] Show validation and save results locally. Verify editing, reverting, switching pages, saving and reopening in an isolated desktop. Update documentation and run tests.

# MonkeyByte CLI updates · 2026-12-22

- [x] Check installed Codex and Kimi Code versions asynchronously at launch. Use official stable release metadata, a daily cache and bounded requests. Skip missing tools and leave bundled Icarus alone.
- [x] Show available updates in a startup popup with installed and available versions, per-tool actions, Update all and dismissal. Offer a manual check and a startup preference.
- [x] Require a user click, avoid active turns, preserve the installation location, verify the result and report errors without elevating privileges.
- [x] Provide independent Install and Uninstall actions in CLI Agents for Codex and Kimi Code. Keep Icarus bundled, confirm the exact path, preserve user data and refresh availability after changes.
- [x] Test version handling, discovery, update execution and UI with isolated fixtures. Document the workflow and run the superbuild and CTest.

Verified on Linux x86-64 with isolated home directories. Installed and removed Codex 0.179.0 and Kimi Code 2.10.2. Drove the Settings actions and startup popup under Xvfb. The superbuild succeeded and CTest reported 122 passed, three live-service tests skipped. Targeted cppcheck found no warnings.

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
