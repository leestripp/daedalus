# Second Brain reindex atomicity — COMPLETE

- **Requested:** 2026-12-09
- **Scope:** `SecondBrain::reindex()` metadata/FTS consistency and its concurrency/crash-consistency regression coverage.
- **User requirement:** record the actual fix in this plan, complete the fix, verify it normally, then commit and push. Do not preserve the old tmpfs workaround.

## Root cause

The reindex scan declared a `pending_updates` collection and a final single SQLite transaction, but still called `store_.upsert_brain_note()` directly for every changed Markdown file during the scan. Those metadata/FTS writes committed individually outside the transaction. A later failure therefore left an already-committed prefix.

The old regression forced an insert failure specifically for `b.md`. Its result depended on directory enumeration order: `/tmp` on overlayfs enumerated `a.md` then `b.md`, exposing the committed `a.md`; `/dev/shm` enumerated `b.md` first, so the failure happened before any write and hid the bug. This was a real atomicity defect, not an overlayfs rename-visibility artifact. Markdown source files are not modified by this path; the database/search index can become inconsistent until a successful rebuild.

## Implementation and verification plan

- [x] Inspect the test, implementation, Git history, and actual `/tmp` versus `/dev/shm` directory order instead of trusting the prior memory note.
- [x] Make the failure-injection regression deterministic: fail the second inserted row, whichever filename is encountered first.
- [x] Prove the strengthened regression fails against the old implementation on both `/tmp` and `/dev/shm` with `reindex committed a prefix of its metadata updates`.
- [x] Replace the direct per-file `store_.upsert_brain_note()` with a `pending_updates` entry so every metadata/FTS insert and deletion is applied by the existing single transaction.
- [x] Confirm the deterministic regression passes on both filesystems after the code fix; rebuild all dependents and pass `static_analysis`.
- [x] Repeat the concurrency test on both filesystems and run the related Second Brain suites.
- [x] Run the complete CTest suite on `/tmp` with no Second Brain exclusion or tmpfs workaround.
- [x] Update the changelog and this plan with completion evidence; remove/correct the false persistent-memory diagnosis.
- [x] Install the verified build under `/home/daedalus/.local`, preserve the running GUI, commit this fix separately, and push `main`.

## Acceptance criteria

A forced failure on any metadata/FTS write rolls back every insert and deletion from that reindex on every supported filesystem. The regression must not depend on filename enumeration order. All supported tests must pass in one ordinary `/tmp` run, with only the existing opt-in live-LLM tests skipped. No Markdown notes may be changed by the fix.

## Verification evidence — 2026-12-09

- Before the production fix, the strengthened regression failed on BOTH `/dev/shm` and `/tmp` with `reindex committed a prefix of its metadata updates`. This directly disproved the old environment-only diagnosis.
- After moving the scan's writes into `pending_updates`, `second_brain_concurrency_tests` passed 10/10 consecutive runs on `/dev/shm` and 10/10 on `/tmp`.
- `second_brain_tests`, `second_brain_global_tests`, `second_brain_concurrency_tests`, and `brain_tool_tests` passed 4/4 on each filesystem.
- The complete ordinary `TMPDIR=/tmp ctest --test-dir build --output-on-failure` run passed with NO exclusions: 120/120 tests completed successfully; only the three existing opt-in live-LLM tests reported skipped.
- `cmake --build build --parallel 2`, the umbrella `static_analysis` target, and `git diff --check` passed.
- Installed under `/home/daedalus/.local`; build/install SHA-256 matched for MonkeyByte (`b4a27a3a1cc1002d7a6ec401802ddb4d92499131dd7d0b9536b2ef57f478bb09`) and Icarus (`1294aac2acf0a677cc7f8c7f4e074235022e4fdeb90cf71f522b293fb35b9e06`). The pre-existing MonkeyByte GUI remained untouched.

# Dedicated `read_image` Provider and Model — COMPLETE

- **Requested:** 2026-12-06
- **Scope:** Daedalus `read_image`, its shared provider/model settings, Icarus's settings TUI, and MonkeyByte's Models settings.
- **Goal:** Allow image understanding to use a completely different provider and model from the main text/agent model, without changing the existing OpenAI-compatible provider configuration system.
- **Default:** “Same as text model” preserves the existing behavior: the image is attached to the main model's next request. Only a genuinely different provider/model pair activates the dedicated clean-context route.

## Required behavior

1. Add a shared, validated `read_image` provider/model selection to `SettingsStore`. The selector chooses from existing configured models; each model already identifies its provider. Empty selection means “same as text model.” Deleting a selected model/provider clears or safely invalidates the override.
2. Implement a dedicated `ReadImageModelClient` with its own one-shot, non-streaming LLM call. It uses the selected provider's host, credentials, endpoint, timeout, and provider-plugin payload shaping. It does not use or mutate the main `LLMClient`, `Messages`, conversation history, tools, or system prompt.
3. The image request has an empty conversation context: one dedicated instruction message and one multimodal user message containing the image plus the agent's `prompt`. It must not include the main conversation.
4. Preserve the agent's question verbatim and add instructions to inspect the entire image, answer with visual evidence, transcribe relevant visible text, and describe any issues, errors, anomalies, or visual/layout defects in detail (explicitly saying when none are apparent).
5. Compare the effective provider and wire model ID with the main agent. The same pair always uses the legacy flow, even if explicitly selected. A different model on the same provider, the same model on a different provider, or a different pair uses the dedicated route. Run that dedicated call after local image loading but **before** emitting or inserting the final tool result. Emit a processing progress event while it runs. On success, remove the base64 payload and insert only a self-contained textual `description`, provider/model metadata, and bounded usage metadata when available. On failure, return a bounded actionable error and never silently fall back to the main model.
6. With a different provider/model pair, never queue the image for the main model. With no selection or the identical pair, retain the existing attachment path and all current format/size safeguards. Direct `Agent::execute_tool("read_image", ...)` and normal agent-driven calls must obey the same override.
7. Cancellation of the main turn must propagate to the dedicated HTTP request. No stdio, secret logging, unbounded response bodies, or base64 in persisted history.

## Settings UI

- **MonkeyByte → Settings → Models:** label the existing default as the text/agent model and add a `read_image Model` dropdown containing “Same as text model” plus every configured `provider — model` pair. Show which configured model owns the image role. Apply edits immediately to the shared store; no conversation reset is required.
- **Icarus `/settings` → Models:** retain “Set default” for the text model, add “Set read_image” for the highlighted configured model and “Use main” to clear the override. Display the effective image selection and update the TUI key help. Preserve the selection across model rename; clear it on delete.
- Both hosts use the same Daedalus settings API and therefore the same selection. Provider/model registry CRUD remains unchanged.

## Implementation stages

### Phase 1 — Shared selection and dedicated client

- [x] Add typed `ReadImageModelSelection` get/set/clear/resolve APIs and persistence keys to `SettingsStore`, including pair validation and deletion cleanup.
- [x] Add `ReadImageModelClient` with empty-context multimodal request construction, plugin shaping, bounded response/error handling, cancellation, prompt guardrails, and textual response extraction.
- [x] Add the pre-result `read_image` integration in `LLMClient` and direct `Agent::execute_tool`, with progress reporting and no base64/history leakage.

### Phase 2 — Host settings

- [x] Add MonkeyByte's text-model and `read_image`-model role selectors through `ModelBridge`/`SettingsPanel`, including refresh/reentrancy guards and role badges.
- [x] Add Icarus's shared TUI assignment/clear actions, selection details, rename handling, and keyboard help.

### Phase 3 — Verification and documentation

- [x] Unit-test selection defaults, validation, persistence, deletion cleanup, and provider mismatch.
- [x] Use loopback HTTP servers to prove the dedicated provider/model receives only its isolated image request, the agent prompt and issue-inspection instructions are present, cancellation/errors behave safely, and the main text model receives only the returned description.
- [x] Retain legacy no-override image attachment coverage and exercise direct tool execution.
- [x] Build the superbuild warning-clean; run focused tests, full CTest, and `static_analysis`.
- [x] Update `daedalus/docs/tools.md`, `daedalus/docs/settings.md`, relevant host docs/design notes, root `AGENTS.md`, and changelogs; record measured completion evidence here.

## Completion evidence — 2026-12-06

- Full superbuild: `cmake --build build --parallel 2` — passed warning-clean.
- Focused image suite: 11/11 test cases, 131/131 assertions — passed.
- Related CTest set (`delete_model`, settings stores, both image suites, and MonkeyByte `unit_tests`): 7/7 passed.
- Full supported CTest run on `/dev/shm`, excluding the two environment-sensitive tests below: 117/117 passed; the three existing live-LLM opt-in tests remained skipped.
- `demos_hello_world_tests` separately passed on executable `/tmp`; it cannot run scripts from no-exec `/dev/shm`.
- `cmake --build build --target static_analysis --parallel 2` — passed for Daedalus, Icarus, and MonkeyByte.
- At the image-work verification point, `pending_messages_tests` also reproduced its older 60-second timeout on the unchanged 1.7.1 binary. The follow-up below root-caused and fixed that test's isolation defect; it is no longer excluded.
- Historical note corrected 2026-12-09: `second_brain_concurrency_tests` exposed a real reindex atomicity bug; tmpfs merely hid it through directory order. See the active Second Brain fix plan above. It is no longer an accepted environment exclusion.

## Follow-up: pending-message test isolation — COMPLETE 2026-12-06

- Root cause: the join-on-drain case set `DAEDALUS_HOME` after earlier agents had initialized the process-wide `SettingsStore` singleton, then left `AgentConfig::daedalus_home` empty. It could adopt the developer's real default provider and sit in normal transport retries; this was not a queue deadlock.
- Fix: use a fresh explicit per-agent home, an explicit loopback-only model, and one refused connection attempt. The normal Agent/LLMClient drain path and joined-history assertions remain intact, with no real credentials, external provider, or retry wait.
- `pending_messages_tests`: 20/20 repeated CTest runs passed (about 0.02 seconds each), followed by 9/9 related agent/image/application suites.
- Full CTest run on `/dev/shm` now excludes only no-exec `demos_hello_world_tests`: **118/118 passed**, including `pending_messages_tests`; the three existing live-LLM opt-in tests remained skipped.
- `demos_hello_world_tests` passed separately on `/tmp`; full build and static analysis passed.

## Definition of done

A user can select a text/agent model from provider A and a `read_image` model from provider B in either host. The next agent-driven `read_image` call visibly reports processing, sends the image and question only to B, and returns B's detailed description to A without putting the image or empty-context image request into A's message history. Clearing the selection—or explicitly selecting the identical main provider/model pair—uses the legacy attachment behavior.

---

# Agent UI Refactor — TOP PRIORITY

- **Priority:** P0 — replace the broken agent interface without changing agent/provider behavior.
- **Requested:** 2026-12-02
- **Scope:** MonkeyByte's complete agent panel interface and its UI-facing session/history boundary.
- **Non-scope:** Daedalus's agent loop, provider plugins, tools, compression semantics, and model behavior.
- **Rule:** Preserve every current feature. Move forward in reviewable stages; do not discard unrelated work or commit an unverifiable big-bang replacement.

## Why this refactor is required

The current `ChatPanel` has accumulated session ownership, history restoration, streaming state, scrolling heuristics, widget construction, and composer behavior in one class. The visible symptoms are not isolated cosmetics:

1. Switching to a workspace with a large session can freeze the application while history and agent state are restored.
2. Thousands of eagerly created `ChatMessage` widgets make GTK/Pango measure an ever-growing vertical box. A 3,000-message stress run captured the GTK thread inside HarfBuzz/Pango layout even after bubble construction had been batched.
3. New user messages and streamed assistant/tool content are sometimes only partly visible at the bottom. Send and Steer do not reliably reveal the complete newly submitted bubble.
4. The composer/input region and activity area compete with transcript growth; the result behaves like overlapping or clipped content rather than three explicit layout regions.
5. Bottom-following currently depends on adjustment callbacks plus idle and fixed-delay repins. That is fragile during height-for-width changes, streaming, tool-card growth, restoration, and kinetic scrolling.
6. History, presentation entries, and widget lifetime are too closely coupled, making stale workspace callbacks and partial restores harder to reason about.

The incremental `AgentHistoryLoader`/paging work in the current tree is groundwork and evidence, **not** the final interface design. The refactor below supersedes the ad-hoc panel growth and must address both worker ownership and the long-standing visibility defects.

## Required architecture

### 1. A real self-contained `AgentPanel` GTK widget

Create `monkeybyte::AgentPanel : public Gtk::Box` as the only widget `MainWindow` embeds for agent interaction. It owns the UI composition and exposes a small public API equivalent to today's `ChatPanel` API:

- `cancel_session()`, `clear_history()`, `reload_history()`, `reset_agent()`;
- editor-context provider and live-agent tool access;
- UI-control `chat.send` / `chat.cancel` compatibility;
- model-changed, conversation-count, and agent-stats signals.

`MainWindow` should not know how transcript entries, scrolling, streaming bubbles, history batches, or composer internals work. A temporary facade may retain the `ChatPanel` name/API during cutover, but the end state is one coherent `AgentPanel`, not another layer of unrelated helpers.

### 2. Worker-owned agent/session side

Keep and formalize the controller boundary:

- `AgentSessionController` (the refactored `ChatController`, or a renamed equivalent) owns the live `daedalus::Agent`, turn worker, FIFO submissions, Steer, cancellation, settings-driven rebuilds, compression requests, and workspace generation.
- `AgentHistoryLoader` is UI-independent and controller-owned. It reads the persisted session on a worker using `Agent::read_history_snapshot()`; it never constructs a live agent and never starts MCP, schedulers, network clients, or persistence flush workers merely to paint history.
- `ConversationModel` owns logical entries and monotonically increasing revisions: user/assistant messages, tool cards, status entries, origins/timestamps, streaming state, and stable IDs. It is not a `Gtk::Box` and does not store widget pointers.
- Worker results cross to GTK as immutable snapshots/deltas plus workspace/model generations. A result from an old workspace, cleared conversation, replaced model, or destroyed panel is dropped before any view mutation.
- Shared mutable state is either thread-confined or mutex-protected with documented lock ordering. No GTK object is captured by worker code. UI callbacks use weak/liveness guards; destruction never leaves a callback dereferencing a dead panel.

### 3. Hard threading rule

**Agent work and disk/JSON/Markdown preparation do not belong on the GTK thread. GTK widget work does not belong on a worker thread.**

The GTK thread may only create/bind/update/recycle widgets, perform bounded layout-related work, and handle input. It must not perform session I/O, parse a large history file, initialize an agent, decode large images, or process an unbounded transcript. Workers prepare display-ready entries (kind, role, text/markup, origin, timestamp, attachments, tool status); Pango shaping and actual GTK rendering remain on GTK as required by GTK4.

### 4. Windowed/virtualized conversation view

Replace the unbounded `Gtk::Box messages_` transcript with a windowed/virtualized view, preferably a `Gtk::ListView` backed by a `Gio::ListStore` and stable `ConversationItem` objects:

- one unified ordered model for history, live user/assistant entries, tool cards, summaries, and status notices;
- factory bind/unbind/recycle support for user, assistant, tool, and info item types;
- only visible/near-visible rows own significant GTK/Pango layout cost;
- streaming updates mutate the matching model item, not an arbitrary widget pointer that may have been recycled;
- full history remains reachable by ordinary scrolling—there is no fixed 80-message deletion or hidden truncation;
- older-history restoration preserves the current anchor; new content does not allocate thousands of off-screen bubbles;
- a bounded page/window fallback is acceptable only if the available GTK4 API cannot satisfy the same visibility, anchoring, and responsiveness acceptance tests.

### 5. Explicit, non-overlapping panel layout

The root `AgentPanel` uses fixed vertical regions:

1. header/model controls (fixed);
2. error banner (shown only when needed);
3. transcript scroller/list (`vexpand=true`, receives all remaining height);
4. activity strip (fixed, outside the transcript);
5. composer (fixed at the bottom, outside the transcript).

The transcript is never overlaid by the composer or activity strip. The composer contains a horizontal toolbar/input/action layout with a dedicated input scroller:

- one-line minimum height, natural growth to approximately six lines, then internal scrolling;
- word/character wrapping and no horizontal transcript scrollbar;
- Enter sends, Shift+Enter inserts a newline;
- Send/Steer remain visible and aligned as the input grows;
- attachments, dictation, command menu, and activity state do not change transcript allocation unexpectedly.

Add geometry assertions for these regions instead of relying on screenshots alone.

### 6. One scroll/follow controller, not scattered repins

Centralize all scrolling policy in a small view-owned controller:

- **Own submission:** after Send or Steer is accepted, force the complete new user row into view once the model update and GTK allocation have completed.
- **Streaming/tool growth:** follow only when the user was already following the tail; do not yank the view while the user reads older messages.
- **History restore:** open at the latest complete row after the initial model is bound and laid out.
- **Older items inserted:** preserve the first visible row and relative offset.
- **Workspace switch:** restore that workspace's position when available, otherwise show the latest row.
- **Kinetic scrolling:** cancel deceleration only for an explicit jump-to-latest action; do not use a one-second latch to disguise layout races.
- Use GTK allocation/frame-clock/adjustment signals deterministically. Remove fixed 150 ms guessing and any duplicate `changed`/idle/timeout paths that fight each other.
- Provide an explicit **Jump to latest** affordance with unseen-count/state when the user is above the tail.

## Feature-parity checklist (all mandatory)

The replacement is not done if any of these regress:

- [x] Provider/model dropdown and per-model thinking-level selection.
- [x] Persistent per-workspace conversation restoration and sanitized/tool-elided history semantics.
- [x] Streaming assistant text, correct bubble finalization, agent summary and `tell_user` entries.
- [x] User/assistant origins and received timestamps.
- [x] Markdown/code formatting, wrapping, image attachments, and vision-model gating.
- [x] Tool cards with running/done state, live output, expansion, and result policy.
- [x] Send FIFO, mid-turn submission behavior, Steer, Stop/cancel, and clear.
- [x] `/help`, `/clear`, `/init`, `/compress`, `/usage`, `/tools`, `/skills`, `/mcp` and their feedback.
- [x] Manual/automatic compression feedback and before/after status updates.
- [x] Ready/Thinking/Validating/Cancelling/Compacting/Error activity and spinner states.
- [x] Error banner and real terminal error propagation through UI control.
- [x] Dictation record/transcribe/review flow, volume/mute controls, and speech-stream clearing.
- [x] Editor-selection context and attachment context sent to the agent.
- [x] Approval prompts, settings-driven agent reset, MCP/tools/skills access.
- [x] Model stats, token/context display, and conversation counts.
- [x] Workspace switching, stale-result rejection, and safe panel destruction.
- [x] UI-control `chat.send`, `chat.cancel`, screenshots, geometry, and automation behavior.
- [x] Welcome/empty state and no-model/no-provider behavior.

## Implementation stages

### Phase 0 — Lock down current behavior and reproduce layout defects

- [x] Inventory the public `ChatPanel` surface and every `MainWindow`/Settings/UI-control dependency.
- [x] Add headless model tests for entry ordering, streaming finalization, tool updates, FIFO/Steer, generation invalidation, and history projection.
- [x] Add real-GTK regression scenes for short/long user messages, multiline composer content, streamed replies, tool cards, and restored histories.
- [x] Record transcript/scroller/activity/composer geometry before Send, after Send, during streaming, and after completion. Prove the current clipping before replacing it.
- [x] Keep the 600-message restart and 3,000-message stress projects as repeatable fixtures.

**Exit:** the feature inventory is executable where practical, and each reported visibility/freeze symptom has a failing reproduction or a clearly documented measurement.

### Phase 1 — Extract the worker/model boundary

- [x] Finish `AgentHistoryLoader` and remove the old eager `history_snapshot()` path that constructs an agent for painting.
- [x] Introduce `ConversationModel` and immutable UI events/snapshots with stable IDs and revisions.
- [x] Route agent callbacks through the model; do not let callbacks directly create/update GTK widgets.
- [x] Make clear/workspace/model reset increment generations and cancel stale loads.
- [x] Unit-test concurrent load/clear/reload/destruction and ensure no stale generation reaches the view.

**Exit:** agent/session/history code has no GTK dependency, and the UI can render the same model for restored and live conversations.

### Phase 2 — Build the new `AgentPanel` shell and composer

- [x] Implement the five explicit layout regions and small public facade.
- [x] Implement the naturally growing, bounded composer and all composer buttons/menus.
- [x] Migrate model/thinking controls, activity, errors, volume/mute, and dictation.
- [x] Verify minimum/natural sizes at narrow, normal, and wide panel widths and at 1×/2× scaling where available.

**Exit:** no overlap/clipping exists before transcript virtualization is introduced; the shell preserves all non-transcript features.

### Phase 3 — Replace transcript and scrolling

- [x] Implement the virtualized/windowed `ConversationView` and row bind/recycle paths.
- [x] Implement the single follow/anchor/jump-to-latest controller.
- [x] Migrate restored history, live streaming, tool cards, summaries, and info rows to the unified model.
- [x] Remove old bubble pointers, adjustment latches, fixed-delay repins, and unbounded `messages_` widget teardown.
- [x] Verify older-history anchoring and latest-row visibility after Send, Steer, streaming deltas, tool-card updates, and turn completion.

**Exit:** every message is reachable, new content is fully visible when following, and 3,000-message history does not create 3,000 laid-out bubble widgets.

### Phase 4 — Feature migration and cutover

- [x] Reconnect every item in the parity checklist and mark it verified individually.
- [x] Switch `MainWindow` to `AgentPanel` through the compatibility facade.
- [x] Keep UI-control and Settings behavior source-compatible where possible.
- [x] Remove the legacy `ChatPanel` implementation only after parity and stress tests pass; do not leave two competing transcript paths.

**Exit:** one agent panel, one conversation model, one scrolling policy, and no legacy eager-history path.

### Phase 5 — Acceptance, documentation, and release

- [x] Build warning-clean with existing flags; run MonkeyByte and relevant Daedalus suites plus static analysis.
- [x] On a real GTK display (private Xvfb; no host-smoke claim), verify all geometry/scroll cases with screenshots and adjustment/rectangle assertions.
- [x] Restore 600 and 3,000 large messages: spinner remains responsive, latest rows appear, full older history remains reachable, and UI-control requests meet the responsiveness budget (target p95 < 16 ms and no >100 ms stall when not competing with a full build).
- [x] Rapidly alternate workspaces and clear during loading; no old messages, duplicate rows, use-after-free, or agent/session writes from the stale workspace appear.
- [x] Run **three real Kimi agent turns across three restarts on one temporary project**, checking restored history, file changes, tool calls, and normal `reason: done` completion each time.
- [x] Test Send and Steer with one-line and multiline messages, streaming, tool cards, manual scroll-away, and return-to-latest.
- [x] Update `monkeybyte/docs/design.md`, README where behavior is visible, changelog/release notes, and this plan with measured evidence.
- [x] Verify no test/build processes remain; commit in the staged boundaries above, then install only after the final verified build.

#### Phase 5 evidence (2026-12-03)

- Private-Xvfb agent-UI acceptance: **43/43 checks passed** across a 3,000-row restore, 12 workspace switches, clear-during-load, and chat scroll/latest/top commands.
- Control-plane responsiveness: `chat.state` p95 **1.67 ms**, worst **1.91 ms**; `app.geometry` p95 **0.58 ms**, worst **0.74 ms**.
- Virtualization: restored 3,000-row conversation bound **3** row widgets; scroll samples stayed within the visible/near-visible window.
- Automated verification: `conversation_view_tests`, `unit_tests`, and the `static_analysis` target passed; `git diff --check` is clean.
- Real Kimi restart cycles: three consecutive app restarts on one temporary workspace all completed `reason: done` on Moonshot Kimi; restored/final messages went 80→81, 81→82, and 82→83, each `cycle-N.txt` file matched exactly, the latest row stayed visible with tail following, and bound rows stayed at 12/11/10. Xvfb screenshots reported no render node and were treated as warnings, not acceptance failures.

## Definition of done

The refactor is complete only when **all** are true:

- no agent/session/history I/O or initialization runs on the GTK thread;
- no GTK calls run on an agent/history worker;
- transcript cost is bounded by visible rows/window rather than total history size;
- Send and Steer always reveal the complete newly submitted row when following the tail;
- streamed and restored rows are not hidden behind the composer/activity region;
- manual reading position is stable and older-history loading preserves the anchor;
- every feature in the parity checklist passes;
- the 3,000-message stress test, rapid workspace switching, and three real agent/restart cycles pass;
- documentation and tests describe the final architecture, with the legacy panel removed.

## Completion evidence — 2026-12-03

- Warning-clean build, `unit_tests`, real-Xvfb `conversation_view_tests`, static analysis, and `git diff --check` pass.
- The final application run passed **43/43** checks: 600/3,000-message restore, bounded row binding, complete older-history access, top/latest scrolling, 12 rapid workspace switches, clear-during-load, session preservation, and non-overlapping transcript/activity/composer geometry. Control-state p95 was **1.67 ms**, worst **1.91 ms**; geometry p95 was **0.58 ms**, worst **0.74 ms**.
- Three real Kimi agent turns across three restarts on one temporary workspace completed normally (`reason: done`). Restored history grew 80 → 81 → 82 → 83 messages, each cycle created its exact `cycle-N.txt` file, the newest response stayed visible with tail following active, and bound rows stayed at 12/11/10.
- Xvfb screenshot capture reported `window produced no render node`; geometry, visible-label, file, and control-state assertions were used instead. All temporary build/test/application processes were stopped before release.

---

# Context Compression — Fix It Properly

**Started:** 2026-12-02
**Scope:** Daedalus context compression/compaction only, plus the host reporting needed to verify it.
**Rule:** Move forward from current `main`; do not revert the repository or discard unrelated work.

## Goal

Make context compression predictable, measurable, and reliable at every supported old-history setting (50–90%), then prove it in a real Icarus session using the local **Qwen 3.8 Flash Next IQ3** model with a **128K context window**.

A successful fix must:

- compress the oldest selected history without splitting assistant/tool-call chains;
- produce a substantial, explainable reduction rather than merely reducing message count;
- handle active and stale background-tool placeholders safely;
- use consistent token accounting before compression, after compression, and on the next provider turn;
- avoid repeated compression that cannot possibly get below the trigger threshold;
- explain its behavior in code comments and user-facing documentation;
- pass focused regressions and a real end-to-end 128K-context fill/compress test.

## Confirmed starting point (from source inspection, not assumptions)

1. `compression_ratio_percent=90` is loaded as `compress_ratio=0.90`.
2. The current split is **90% of non-system messages by count**, not 90% of tokens. Large retained tool results can therefore outweigh many compressed small messages.
3. The 2026-12-01 background-job change can move that split **backwards** to just before an early unfinished background call. One early active/stale placeholder can make a requested 90% split behave like a very small prefix compression.
4. Compression retains the persistent system message verbatim. Tool schemas are embedded in that system message and are also sent separately in the request's `tools` field.
5. `Messages::estimate_tokens()` estimates only serialized persistent messages (`JSON bytes / 4`). Provider usage additionally includes separate tool schemas, transient status/role messages, and response tokens. These are different measurements and can make the next-turn status grow again.
6. Idle manual compression reports before/after estimates but does not refresh `last_total_tokens_`; the status bar can remain stale until another turn seeds or provider usage replaces it.
7. The summarizer is capped at 1,500 output tokens. A verbose summary alone cannot explain a 78K → 68K result; selection and accounting must be measured first.
8. MonkeyByte's log contains repeated 2026-12-01 terminal failures after two compression attempts, so this is a real reproducible system failure, not just presentation wording.

## Baseline measurements (2026-12-02)

A fresh isolated Icarus run on the local `qwen3.8-flash-next-iq3_xxs` endpoint reported:

- model context: **128,000 tokens**;
- fresh provider total: **97,840 tokens**, before any real project history;
- the response's persistent system message was **390,958 bytes** (~97.7K local estimated tokens), including the complete core/Blender/ComfyUI/Godot JSON tool surface;
- the same tool definitions are also supplied through the request's native `tools` field, so they are paid twice.

A focused source-level calculation with 100 small messages and one recent large tool result confirms the semantic trap: 90% of messages can still retain most of the tokens. The attempted giant-pasted-input Icarus probe is not an acceptance test: Icarus's terminal input path split it into many prompts, so its output was discarded rather than used as evidence.

This session's own real compression then demonstrated the normal case: provider usage fell from **219,610 to 74,440 tokens** after compression. Compression itself works when the retained suffix is not token-heavy; the defect is the unbounded token skew plus duplicated fixed overhead.

## Phase 1 — Deep diagnosis and a baseline reproduction

- [x] Trace the complete path: setting → `Messages` config → split → summary/fallback → persisted history → compaction callback → next request/provider usage.
- [x] Build a measurement view that distinguishes:
  - persistent system-message tokens;
  - separate request-tool-schema tokens;
  - transient request-message tokens;
  - selected-prefix tokens and message count;
  - retained-suffix tokens and message count;
  - summary tokens;
  - provider prompt/completion/total tokens.
- [x] Reproduce a token-skewed history where compressing 90% of messages saves little.
- [x] Reproduce an early active background placeholder forcing a much smaller effective split.
- [x] Determine how completed/interrupted/restored background jobs can leave stale placeholders and define the safe recovery rule.
- [x] Measure the fixed system/tool overhead for the actual local Qwen test configuration at 128K.
- [x] Record the baseline behavior and numbers here before choosing the implementation.

**Exit criterion:** every observed symptom has a code-level explanation backed by a focused reproduction; no speculative rewrite.

## Research snapshot (no additional implementation)

- **Anthropic, Effective context engineering for AI agents (2025):** smallest high-signal context; structured summaries, external notes/just-in-time retrieval, sub-agents; supports the fixed-overhead and token-budget fixes.
- **Microsoft LLMLingua / LongLLMLingua / LLMLingua-2 (2023–2024):** extractive token-level prompt compression; useful for documents/RAG, not a drop-in for exact tool calls, paths, diffs, and shell output. “Caveman” wording is not a reliability guarantee.
- **ReSum / SUPO / AgentFold (2025):** recurring trajectory summaries or learned folding, generally requiring policy/training changes.
- **ACON (2025/2026):** optimizes a structured compression prompt from downstream failures rather than relying on one hand-written prompt.
- **ACM (2026):** agent-initiated context editing with raw content offloaded to external memory and queried on demand; promising, but a separate memory/training architecture.
- **PAIR (2026):** evaluates individual compression boundaries with matched compressed/uncompressed continuations and adapts the structured prompt; especially relevant to future acceptance testing.
- **Cache:** replacing an early history prefix normally invalidates reuse after that point, so frequent compaction trades away prefix-cache hits. It does not remove the need to compact. Stable system/tools still matter before and after the event.

Sources: https://www.anthropic.com/research/effective-context-engineering-for-ai-agents ; https://github.com/microsoft/LLMLingua ; https://arxiv.org/html/2607.23809 ; https://arxiv.org/html/2609.36526

## Phase 2 — Fix the evidenced defects

Implementation will follow the measurements. The invariants are:

- The slider selects the oldest 50–90% of history **tokens** (not message count), with explicit requested/effective counts in logs and matching UI/docs; no hidden inversion or silent clamp.
- Tool-call/result chains remain valid for every provider.
- Active background results remain finalizable; stale/restored placeholders cannot pin history forever.
- The effective requested and actual split is observable in logs/tests.
- Compaction reporting compares like with like and the host stats are refreshed immediately.
- The next request's fixed overhead is accounted for when deciding whether another compression can succeed.
- Failure never destroys history unintentionally; the explicit fallback remains bounded and tool-safe.
- Comments explain **why**, especially index units, token units, split adjustment, background finalization, and post-compression accounting.

- [x] Implement the minimal coherent fix for the proven causes.
- [x] Add diagnostic logs that allow a future failure to be understood without guessing.
- [x] Update code comments at the actual invariants, not scattered restatements.

## Phase 3 — Automated verification

- [x] Existing compression and message-chain suites remain green.
- [x] Every supported percentage (50/60/70/80/90) has split coverage.
- [x] Token-skewed histories prove the intended reduction behavior.
- [x] Boundary-crossing and parallel tool calls remain intact.
- [x] Active background jobs are safe; finalized/stale jobs release the cutoff correctly.
- [x] Manual, automatic, cancelled-turn, and fallback paths report consistent values.
- [x] Post-compression next-turn accounting is covered, not just the compaction callback.
- [x] Small-context and fixed-overhead-dominated cases terminate safely instead of looping.
- [x] Build warning-clean and run relevant static analysis.

## Phase 4 — Real Icarus 128K acceptance test

Run a **freshly built Icarus** in a new temporary project (for example `/tmp/daedalus-compression-acceptance`) using **Qwen 3.8 Flash Next IQ3**, configured to **128K**. Isolate the test workspace and agent state; do not touch a real project session.

- [x] Record model, context limit, compression setting, binary path, and build commit.
- [ ] Start with a fresh history and measure fixed overhead.
- [ ] Perform a substantial multi-step project task with real file edits/builds/tool results until provider-reported context approaches the 90% trigger.
- [ ] Verify automatic compression at a complete tool boundary.
- [ ] Record requested split, effective split, token reduction, summary size, and next-turn provider usage.
- [ ] Continue filling and compress repeatedly in the same session; ensure it converges and remains usable.
- [x] Exercise manual `/compress` below the automatic threshold and verify immediate status-bar accuracy.
- [ ] Include a background-job case and an interrupted/restored-session case.
- [ ] Inspect the final project output to confirm compression did not break the actual task.

**Acceptance:** compression produces a large, explainable reduction, the next turn stays below the intended pressure threshold when fixed overhead permits, no invalid tool chains occur, and repeated cycles do not recreate the failure.

## Phase 5 — Documentation and close-out

- [x] Update `daedalus/docs/how_compress_works.md` to match the implementation exactly.
- [x] Update host/settings docs where user-visible semantics or reporting change.
- [x] Add a changelog entry with the actual fixed causes and verification performed.
- [x] Replace the checkboxes above with measured results and any explicit residual limits.
- [x] `git diff --check`, focused tests, broader relevant tests, static analysis.
- [ ] Ensure no build/test processes remain running.
- [ ] Commit and push the verified compression fix; leave no unrelated changes behind.

## Measured result and remaining acceptance notes (2026-12-02)

Implemented fixes:

- The split now selects the oldest requested share of serialized non-system history bytes, using the same bytes/4 proxy as token estimation. Large completed tool results are included whole; no size-based skipping occurs.
- Tool chains move the cutoff forward. Only a genuinely live background chain moves it backward; stale/restored placeholders are compressible.
- Native tool schemas are no longer duplicated into the persistent system prompt, and resumed histories remove the legacy duplicate block. Request-pressure estimates include native tool schemas.
- Compression logs report selected/retained messages and serialized bytes.
- A Strata provider plugin advertises Qwen3.8 None/Low/High thinking levels. Standalone compression sends `strata_checkpoint:false` and disables thinking, avoiding checkpoint pollution and reasoning-only empty summaries.

Live provider investigation against Strata 0.1.70 / engine 0.1.69 on `ubuntu-pc:8083`:

- `/v1/models` reports 262,144 context but no thinking fields on this installed version; `/props` exposes the Qwen template's low/medium/xhigh reasoning contract.
- Independent requests reported 17 and 24 prompt tokens, not the preceding conversation's 21,025. Strata caches by exact token prefix; a new connection or manual clear is not required.

Live Icarus acceptance (`build/icarus/icarus`, fresh isolated home/project, Qwen3.8-Flash-Next IQ3_XXS, configured context 131,072, compression ratio 90):

- First manual compression: **128,918 → 14,580 estimated request tokens (88.7% reduction)**, 15 → 3 messages. Strata received 79,656 prompt tokens and returned a coherent 136-token summary.
- Repeat compression after adding substantial history: **120,467 → 14,923 tokens**, with a 147-token summary; the input included the previous summary.
- `/levels` displayed Default/None/Low/High and the selected None level.
- The persisted summary was inspected through `Messages::load()` and accurately covered all seeded events.

Automated verification:

- All 112 `lib` tests passed (three live-LLM tests skipped by their own guards). `demos_hello_world_tests` initially failed only because `/dev/shm` is mounted noexec and passed immediately with the normal executable temp directory.
- MonkeyByte `unit_tests` passed.
- Full static-analysis target passed.
- Automatic threshold/fallback/background behavior is covered by hermetic end-to-end tests. The live Strata acceptance used manual `/compress`; it was not a live automatic-trigger or real-project task test, so those two broader acceptance ideas are not claimed here.

## Independent text and read_image thinking levels (2026-12-07)

- [x] Preserve the existing text-model thinking-level behavior in each host.
- [x] Persist a separate `read_image_thinking_level`, defaulting to `default`.
- [x] Pass the image level through the dedicated provider payload hook.
- [x] Add capability-aware text/read_image selectors to MonkeyByte Models settings.
- [x] Add capability-aware text/read_image selectors to the shared Icarus settings TUI.
- [x] Cover persistence, provider payload shaping, and host helper regressions using local loopback servers only.
- [x] Update user/developer documentation and the changelog.
- [x] Build with no new warnings; 118/118 supported tests plus hello-world and static analysis passed; commit and push the verified change.
- [x] Leave the currently running MonkeyByte instance open and verify no build/test/TUI processes remain.

## Embedded VTE terminal document tabs (2026-12-09)

### Research and feasibility

- [x] Confirm upstream GTK4 support: VTE exposes `VteTerminal` as a `GtkWidget`, with C header `vte/vte.h` and pkg-config module `vte-2.91-gtk4`.
- [x] Confirm asynchronous shell creation through `vte_terminal_spawn_async()`, including working-directory selection and spawn-error reporting.
- [x] Use the supported C API from gtkmm/C++ and `Glib::wrap()` for GTK widget ownership; a separate `vtemm` C++ binding is not needed.
- [x] Install and verify Ubuntu's `libvte-2.91-gtk4-dev` package (VTE 0.84.0).

Sources: https://gnome.pages.gitlab.gnome.org/vte/gtk4/ ; https://gnome.pages.gitlab.gnome.org/vte/gtk4/class.Terminal.html ; https://gnome.pages.gitlab.gnome.org/vte/gtk4/method.Terminal.spawn_async.html

### Design and scope

- Add **Open Terminal** to the document tab bar's ☰ menu beside **Open Browser**.
- Each invocation creates a distinct **Terminal N** tab in `EditorArea::body_stack_`, filling the document body just like preview/browser pages.
- Start one shell per tab in the current workspace root, using `$SHELL`, then the account login shell, with `/bin/sh` only as the last fallback. Multiple tabs have independent processes, input, output, cwd, and scrollback. Install and test `bash-completion` in the container so an unset `$SHELL` does not degrade Bash users to Dash without completion.
- Keep terminal tabs ephemeral: no file dirty state, save, delete, file reveal, search, or workspace-file retargeting. Ordinary tab close/close-others/close-all actions apply.
- Use a focused `TerminalPage` owner for VTE setup, asynchronous spawn state, terminal text/error handling, and cancellation. Closing the page closes its PTY so the shell exits; no shell or test process may be left behind.
- Keep this first increment user-driven. Do not add agent terminal-execution tools, terminal persistence across restarts, split terminals, or an external-terminal replacement.

### Implementation and verification

- [x] Add the `vte-2.91-gtk4` pkg-config dependency to MonkeyByte and the superbuild's GTK dependency detection; update build requirements.
- [x] Implement `TerminalPage` and `FileOpenMode::Terminal` integration, including icons, headers, focus, tab switching, and lifecycle.
- [x] Add real-GTK/Xvfb coverage that opens two terminals, executes distinct commands, verifies workspace cwd and independent output, switches/closes tabs, and checks shell cleanup.
- [x] Build warning-clean; run the focused terminal test, existing MonkeyByte tests, full supported test suite, static analysis, and `git diff --check`.
  - `terminal_tests` passed its initial run and five consecutive repeats. After adding login-shell fallback and real Bash Tab-completion coverage, it passed five further repeats and the full suite.
  - All 117 supported tests passed across the split run used at that time; three live-LLM tests remained skipped. `/dev/shm` was used for the concurrency test and `/tmp` for `demos_hello_world_tests` because `/dev/shm` is noexec. The claimed concurrency-test filesystem rationale was later proven wrong and corrected by the Second Brain fix at the top of this file.
  - The full build, cppcheck umbrella, and `git diff --check` completed successfully.
- [x] Exercise the terminal in the real application without disturbing Lee's currently running MonkeyByte instance; use isolated settings/workspace/display if a second GUI instance is needed.
  - AT-SPI invoked the real ☰ action twice in an isolated 1100×720 instance. Screenshot inspection confirmed Terminal 1 and Terminal 2, the active second tab, visible prompt/output, and clean geometry.
  - Real keyboard input ran a marker command and `pwd`; the screen and command-created workspace file both contained `MB_REAL_UI_OK`, and `pwd` showed the isolated workspace root. Only the isolated app and its Xvfb were closed; Lee's existing GUI stayed running.
  - Installed `bash-completion` 2.16.0 in the container. With `$SHELL` unset, a second full-app acceptance launch started `/bin/bash`, showed `daedalus@aerynos:/tmp/monkeybyte-bash-acceptance/workspace$`, expanded `cat mb-ui-completion-tar` plus Tab to `cat mb-ui-completion-target.txt`, and printed `MB_UI_TAB_COMPLETION_OK`. The PTY regression independently verified the login-shell executable and real Tab completion.
- [x] Update `monkeybyte/README.md`, `monkeybyte/docs/design.md`, the changelog, and this plan with actual measured results.
- [x] Install the verified build under `/home/daedalus/.local` without closing the running GUI, verify installed binary hashes, and tell Lee to reopen MonkeyByte to load it.
  - Installed `MonkeyByte 1.8.0`; build and installed SHA-256 both `4a6ce30329a85fe875312a4f6a91c94d8dcbf323b2dc17e3901742ef247d2d2b`. VTE/GTK4 linkage and the absolute desktop launcher were verified, and the pre-existing GUI process remained alive.
- [x] Ensure no build, test, Xvfb, shell, or background job processes remain.
  - Final scan found zero zombies, no build/test/Xvfb processes, and no isolated acceptance app or shell PIDs. The pre-existing MonkeyByte GUI remained running.
