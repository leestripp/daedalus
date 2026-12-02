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

## Phase 1 — Deep diagnosis and a baseline reproduction

- [ ] Trace the complete path: setting → `Messages` config → split → summary/fallback → persisted history → compaction callback → next request/provider usage.
- [ ] Build a measurement view that distinguishes:
  - persistent system-message tokens;
  - separate request-tool-schema tokens;
  - transient request-message tokens;
  - selected-prefix tokens and message count;
  - retained-suffix tokens and message count;
  - summary tokens;
  - provider prompt/completion/total tokens.
- [ ] Reproduce a token-skewed history where compressing 90% of messages saves little.
- [ ] Reproduce an early active background placeholder forcing a much smaller effective split.
- [ ] Determine how completed/interrupted/restored background jobs can leave stale placeholders and define the safe recovery rule.
- [ ] Measure the fixed system/tool overhead for the actual local Qwen test configuration at 128K.
- [ ] Record the baseline behavior and numbers here before choosing the implementation.

**Exit criterion:** every observed symptom has a code-level explanation backed by a focused reproduction; no speculative rewrite.

## Phase 2 — Fix the evidenced defects

Implementation will follow the measurements. The invariants are:

- The slider keeps a clear, documented meaning; no hidden inversion or silent clamp.
- Tool-call/result chains remain valid for every provider.
- Active background results remain finalizable; stale/restored placeholders cannot pin history forever.
- The effective requested and actual split is observable in logs/tests.
- Compaction reporting compares like with like and the host stats are refreshed immediately.
- The next request's fixed overhead is accounted for when deciding whether another compression can succeed.
- Failure never destroys history unintentionally; the explicit fallback remains bounded and tool-safe.
- Comments explain **why**, especially index units, token units, split adjustment, background finalization, and post-compression accounting.

- [ ] Implement the minimal coherent fix for the proven causes.
- [ ] Add diagnostic logs that allow a future failure to be understood without guessing.
- [ ] Update code comments at the actual invariants, not scattered restatements.

## Phase 3 — Automated verification

- [ ] Existing compression and message-chain suites remain green.
- [ ] Every supported percentage (50/60/70/80/90) has split coverage.
- [ ] Token-skewed histories prove the intended reduction behavior.
- [ ] Boundary-crossing and parallel tool calls remain intact.
- [ ] Active background jobs are safe; finalized/stale jobs release the cutoff correctly.
- [ ] Manual, automatic, cancelled-turn, and fallback paths report consistent values.
- [ ] Post-compression next-turn accounting is covered, not just the compaction callback.
- [ ] Small-context and fixed-overhead-dominated cases terminate safely instead of looping.
- [ ] Build warning-clean and run relevant static analysis.

## Phase 4 — Real Icarus 128K acceptance test

Run a **freshly built Icarus** in a new temporary project (for example `/tmp/daedalus-compression-acceptance`) using **Qwen 3.8 Flash Next IQ3**, configured to **128K**. Isolate the test workspace and agent state; do not touch a real project session.

- [ ] Record model, context limit, compression setting, binary path, and build commit.
- [ ] Start with a fresh history and measure fixed overhead.
- [ ] Perform a substantial multi-step project task with real file edits/builds/tool results until provider-reported context approaches the 90% trigger.
- [ ] Verify automatic compression at a complete tool boundary.
- [ ] Record requested split, effective split, token reduction, summary size, and next-turn provider usage.
- [ ] Continue filling and compress repeatedly in the same session; ensure it converges and remains usable.
- [ ] Exercise manual `/compress` below the automatic threshold and verify immediate status-bar accuracy.
- [ ] Include a background-job case and an interrupted/restored-session case.
- [ ] Inspect the final project output to confirm compression did not break the actual task.

**Acceptance:** compression produces a large, explainable reduction, the next turn stays below the intended pressure threshold when fixed overhead permits, no invalid tool chains occur, and repeated cycles do not recreate the failure.

## Phase 5 — Documentation and close-out

- [ ] Update `daedalus/docs/how_compress_works.md` to match the implementation exactly.
- [ ] Update host/settings docs where user-visible semantics or reporting change.
- [ ] Add a changelog entry with the actual fixed causes and verification performed.
- [ ] Replace the checkboxes above with measured results and any explicit residual limits.
- [ ] `git diff --check`, focused tests, broader relevant tests, static analysis.
- [ ] Ensure no build/test processes remain running.
- [ ] Commit and push the verified compression fix; leave no unrelated changes behind.
