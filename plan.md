# Terminal approval parity with execute_bash — COMPLETE

## Request and correction

Lee explicitly rejected the separate mandatory `terminal.send` **Send Once**
dialog. Terminal input must follow the existing `execute_bash` approval logic,
including Bash auto-approve and approval caches. Do not invent approval policy
without asking Lee.

## Implementation

- [x] Add public `daedalus::request_bash_command_approval`, implemented with
  the same `ToolHandler` calls and remember-approvals behavior as `BashTool`.
- [x] Route `MainWindow::approve_terminal_send` through that bridge on the
  agent/HTTP worker; remove the terminal-only dialog and pending-gate registry.
- [x] Keep target ownership validation and the post-approval PTY write on GTK.
- [x] Update `app_ui_control` descriptions, `AGENTS.md`, design docs, changelog,
  and persistent Second Brain guidance to forbid a second approval policy.
- [x] Add regression coverage for auto-approve, remembered approvals,
  ask-every-time when remembering is disabled, and denial.

## Verification

- [x] Focused build: approval tests, MonkeyByte, unit tests, terminal tests.
- [x] `approval_control_tests`, `unit_tests`, and `terminal_tests`: 3/3 passed.
- [x] Full build and CTest suite: 117 passed, 3 live-LLM skipped, 0 failures.
- [x] Umbrella static analysis and `git diff --check` passed.
- [x] Install matching MonkeyByte/Icarus binaries under `/home/daedalus/.local`
  without closing Lee's running GUI. SHA-256: MonkeyByte
  `8a62dbd0a55f47b302a61a601f747827049c0115a10a364fae0b3724a1dca1a9`;
  Icarus `edace931ee5e25efb849c9b2a56549e1268e928f0766a09be9b0e6db8ef6d0d9`.
  The existing GUI PID 78090 was preserved and must be reopened to load the fix.
- [x] Commit and push the correction.
