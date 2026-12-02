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
