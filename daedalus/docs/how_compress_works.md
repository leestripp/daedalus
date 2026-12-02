# How Context Compression Works

daedalus has a context compression system that keeps conversations manageable during long tasks. Its **configurable split** summarizes the oldest non-system history while retaining the newest history verbatim. The default is **80/20**: select approximately 80% of serialized history bytes (the same bytes/4 proxy used by the token estimator), keep the remaining 20%. Whole messages are never cut.

MonkeyByte's Agent settings provide a slider and icarus's Agent settings provide a dropdown. Both offer **50%, 60%, 70%, 80%, and 90%** in the shared `compression_ratio_percent` setting. The percentage controls the old-history portion, not the 90%-of-tokens automatic trigger.

The split moves forward when necessary to preserve complete tool-call chains, or backward to retain a genuinely active background process result that can still be finalized. Correct provider message structure and finalizable jobs take precedence over hitting the requested percentage exactly. Completed calls and stale/restored background placeholders are never skipped merely because they are large.

---

## Algorithm Overview

```
BEFORE: [system, oldest whole messages ..., newest whole messages ...]
              ─── about 80% of history bytes ─── ─── remaining 20% ───
                       ↓                                      ↓
                CONVERT TO PLAIN TEXT                    KEEP INTACT
                       ↓                                      ↓
                  PASS TO LLM                          (stays in messages)
                       ↓
                  GET SUMMARY
                       ↓
AFTER:  [system, user(summary), retained recent suffix]
```

| Region | Action | Why |
|--------|--------|-----|
| **Selected older portion** | Converted to plain text → sent to LLM → replaced by summary | Most tokens are here; old context |
| **Remaining recent portion** | Kept intact in messages array | Recent work, agent needs this to continue |
| **Split Point** | Adjusted to NOT break a tool call pair | Prevents orphaned tool_calls / orphan tool results |

### Why This Works

1. **No orphaned tool_calls**: The split is at a SAFE point (after a completed tool call chain or after any non-tool message)
2. **Summary captures the past**: The LLM summary condenses the bulk of old context
3. **Recent context preserved**: The retained recent portion gives the agent a tight window to continue work
4. **Clean message chain**: `[system, user(summary), suffix]` - the first message after system is a user message, which strict chat templates require

---

## Safe Split Point (Critical)

The configured split point must NOT fall in the middle of a tool call chain. A tool call chain looks like:

```
[assistant, tool_calls: [{id: "X"}]]   ← tool call
[tool, tool_call_id: "X", content: ...] ← tool result
```

If we split between these two, the tool result becomes orphaned (its tool_call_id is in the "compressed" section that no longer exists in the messages array). This would cause the API to return 400 errors.

### Algorithm

```cpp
// 1. Measure every non-system message using the same serialized JSON
//    bytes/4 proxy as estimate_tokens(). Select the smallest whole-message
//    prefix reaching ratio * total_history_bytes.
target = whole_message_prefix_reaching(config_.compress_ratio * total_bytes);

// 2. Extend the prefix FORWARD until every result paired with one of its
//    assistant tool_calls is also selected. Never orphan a role=tool result.

// 3. Move the cutoff BACKWARD before an assistant/tool chain containing a
//    status="background" result only while its process is genuinely live
//    or has a queued completion. A restored stale placeholder is eligible
//    for summarization and cannot pin the cutoff forever.

// 4. split_messages() and get_compression_indices() share this result.
return target; // count of selected non-system messages
```

### Edge Case: Insufficient Safe Split

If a tool chain crosses the requested boundary, the split moves forward beyond the configured target. A live background chain can instead move it backward. The effective compressed percentage can therefore differ from the setting. This is intentional: preserve a valid chain and a finalizable background result rather than an exact percentage. The compression log reports selected message counts plus selected/retained serialized bytes.

---

## Compression Flow

```
1. EXTRACT CONFIGURED OLDER PREFIX (safe split)
   │
   ├── get_compression_indices() → (start_idx, end_idx)
   └── Make a COPY of messages [start_idx, end_idx)

2. CONVERT COPY TO PLAIN TEXT
   │
   └── messages_to_plain_text(middle_copy)
       (originals remain untouched during the summary request)

3. SEND TO LLM
   │
   ├── Build compression prompt
   └── call_llm_for_summary(prompt), up to 3 attempts
       (fresh request: one user message, no chat history or tool schemas;
        the complete selected plain-text prefix is sent without size skipping)

4. IF LLM SUCCEEDS
   │
   ├── Delete exactly [start_idx, end_idx)
   ├── Rebuild: [system, user(summary), ...retained suffix]
   └── outcome = Compressed

5. IF LLM FAILS
   │
   ├── FALLBACK: delete exactly the SAME safe range, without a summary
   └── outcome = FallbackDeleted

6. CONTINUE MAIN LOOP
   │
   └── Both reductions fire on_compaction(); never orphan tool results.
```

---

## Trigger Methods

All three trigger methods converge on the same cycle-boundary
checkpoint and the same `Messages::compress()` pipeline — they differ
only in WHO asks.

### Method 0: Agent-Triggered Compression (`compress_context` tool)

The agent can request compression itself via the model-facing
`compress_context` tool (restored 2026-08-14, §COMPRESS-TOOL):

```
Model emits compress_context({"reason": "..."}) tool call
    │
    ▼
LLMClient::run_agent_cycle() executes the tool
    │
    ▼
handle_compress_context_result() sets compress_requested_ flag
    │
    ▼
Cycle-boundary checkpoint (same as Method 1/2 below) performs
the actual compression — NEVER inline, so in-flight tool calls
are never interrupted and the message chain stays valid
```

The tool result tells the model compression is *scheduled*, not done,
so it continues its work normally. The `reason` argument lands in the
log (`[COMPRESS] Agent requested context compression: <reason>`).

The context-status block nudges the agent toward this tool once
context pressure passes 70%, so it can shed stale history BEFORE the
hard 90% auto-trigger.

### Method 1: Host-Triggered Compression (`Agent::compress_context()`)

> **Note:** the model-facing `compress_context` tool (Method 0) funnels
> into this exact mechanism — the tool result sets the same deferred
> flag, so everything below applies to both.

**When to use:**
- Context is getting large but not yet at 90% threshold
- Host wants to clear history and start fresh with a summary
- After completing a major task milestone

**Semantics:**
- **Idle (no turn running):** compresses immediately, synchronously on
  the caller's thread; `on_compaction()` fires from that thread. If
  there is nothing to compress yet, the request carries over to the
  next turn's first cycle.
- **Busy (turn running):** deferred to the end of the current agent
  cycle (the same checkpoint as the 90% trigger) — honored even if the
  turn is cancelled.

**Flow:**
```
Host calls agent.compress_context()
    │
    ▼
┌─────────────────────────────────────────┐
│ messages_->compress() called            │
│                                         │
│ 1. Extract configured prefix (safe split)       │
│ 2. Convert COPY to plain text           │
│    (originals are NOT deleted yet)      │
│ 3. Send to LLM for summary              │
└─────────────────────────────────────────┘
    │
    ▼
┌─────────────────────────────────────────┐
│ If LLM succeeds:                        │
│ → Delete middle, rebuild with summary   │
│ → messages_ = [system, user(summary), retained suffix]
│ → outcome = Compressed                  │
│                                         │
│ If LLM fails (all 3 attempts):          │
│ → FALLBACK: delete same safe prefix   │
│   (context reduced, no summary)         │
│ → outcome = FallbackDeleted             │
│                                         │
│ Both outcomes fire on_compaction() —    │
│ the context changed in both cases.      │
└─────────────────────────────────────────┘
```

### Method 2: Automatic Compression (90% Token Threshold)

**When it triggers:**
- `tokens / max_context_size >= 0.90` (90%)
- Automatically detected after each agent cycle

**Flow:**
```
Agent Cycle Completes
    │
    ▼
┌─────────────────────────────────────────┐
│ Token Check                             │
│                                         │
│ if (messages_->should_compress(tokens)) │
│     → compress() called                 │
│     → Configured prefix deleted                 │
│     → Summary added if LLM succeeds     │
└─────────────────────────────────────────┘
    │
    ▼
┌─────────────────────────────────────────┐
│ Continue Main Loop                      │
│                                         │
│ iteration_count_ = 0                    │
│ last_total_tokens_ = 0                  │
│ continue;  ← DON'T exit to user input   │
└─────────────────────────────────────────┘
```

---

## The `Messages` Class

**Location:** `src/core/Messages.h` / `Messages.cpp`

### Message origin envelope (§MSG-HEADERS, 2026-10-04)

Every message carries a `_meta` origin envelope, stamped by the library
at creation:

```json
{"role": "user", "content": "…",
 "_meta": {"source": "trigger:nightly-backup",
           "received_at": "2026-10-04 07:27:44 UTC"}}
```

- `source` — free-form `kind:id` string: `user:<name>`, `assistant`,
  `tool:<name>`, `system:context-compression`, `system:context-status`,
  `a2a:<agent>`, `trigger:<name>`, `email:<addr>`, ... New source kinds
  need no schema change. Hosts tag non-interactive ingress via
  `Agent::submit_user_message(text, imgs, source)`.
- `received_at` — **always UTC** with an explicit ` UTC` zone indicator
  (§MSG-HEADERS-UTC). The user and the agent may run in different
  timezones (Sydney vs New York); UTC is the single standard reference
  so the model can compare message times. Never local time.
- At payload-build time `Messages::wire_render()` expands `_meta` into
  a visible one-line wire header —
  `[from: trigger:nightly-backup · received 2026-10-04 07:27:44 UTC]` —
  and strips `_meta` from the wire copy, so strict providers never see
  an unknown message key. The stored chain keeps `_meta` untouched, so
  the rendered header is byte-stable across turns (prefix-cache safe).
- Why: without origin/time the model cannot tell an old, already-
  addressed message from a fresh one — a compression summary reads
  like a repeating event, a re-fired trigger is indistinguishable from
  the human user, a crash-restored prompt looks new. The compression
  summary below is stamped `system:context-compression` for exactly
  this reason.
- Legacy histories without `_meta` load and pass through unchanged.

### Configuration

```cpp
struct MessageCompressionConfig {
    size_t max_context_size = 1000000;     // API token limit
    float compress_threshold = 0.9f;       // Trigger at 90%
    size_t max_compress_output = 1500;     // Max tokens in summary
    float compress_ratio = 0.80f;          // Oldest 80% of history bytes; keep recent 20%
    std::string model = "MiniMax-M2.7";
    std::string api_url;
    std::string api_key;
    double temperature = 0.0;              // MUST be pre-clamped by LLMClient via
                                           // ProviderPlugin::clamp_temperature()
                                           // (§BUG-COMPRESS-TEMP — see below)
    int compression_timeout = 30;          // Base seconds; retries use 2x/4x (30/60/120)
    bool debug_output = false;
};
```

### Key Methods

| Method | Purpose |
|--------|---------|
| `should_compress(tokens)` | Check if compression needed (threshold) |
| `compress()` | Main entry point - deletes configured prefix, compresses copy |
| `get_compression_indices()` | Returns (start, end) for configured prefix with SAFE split |
| `replace_messages(json)` | Replace messages_ with compressed version |

---

## Compression Algorithm Details

### Step 1: Find Safe Split Point at the Configured Percentage

```cpp
get_compression_indices():
    // Prefix [1, end) is selected by serialized history bytes, not by
    // message count. Adjust only at whole-message safe boundaries as above.
    target = compute_safe_split()
    return (1, 1 + target)  // start=1, end=exclusive
```

### Step 2: Summarize First, Delete After

```cpp
compress():
    auto [start_idx, end_idx] = get_compression_indices()

    // Make COPY; originals stay intact until the summary succeeds
    json prefix_copy = messages_[start_idx to end_idx)

    // Convert COPY to plain text
    string plain_text = messages_to_plain_text(prefix_copy)

    // Call LLM for summary (3 attempts, growing timeouts:
    // compression_timeout, 2x, 4x — default 30s/60s/120s)
    string summary = call_llm_for_summary(prompt)

    if (summary.empty()) {
        // LAST-RESORT FALLBACK: delete the same configured safe prefix so the
        // next API call cannot overflow the context window.
        messages_.erase(start_idx, end_idx)
        return {FallbackDeleted, {}};  // context reduced WITHOUT a summary
    }

    // Success: delete middle, rebuild as
    // system + user(summary) + retained recent suffix
    ...
    return {Compressed, new_messages.dump()};
```

`compress()` returns a `CompressResult` whose `outcome` distinguishes
four endings (`Compressed`, `NothingToCompress`, `FallbackDeleted`,
`Failed`). Callers fire `on_compaction()` for both `Compressed` and
`FallbackDeleted` — the fallback delete is a real context reduction and
hosts must see it — and do not schedule a retry after a fallback delete.

---

## Request overhead and provider-specific summarization

Compaction before/after estimates include both persistent history and the native request tool-schema bytes. Tool JSON is sent only in the native `tools` field; it is not duplicated into the persistent system prompt. Resumed sessions remove the legacy duplicate schema block once. This keeps fixed request overhead visible instead of attributing it to conversation history.

The summarization HTTP request is independent of the ongoing chat: it contains one user prompt, no previous `messages` array and no tool schemas. Provider plugins can shape that request. For Strata, Daedalus sends `strata_checkpoint: false` and disables Qwen thinking for the one-shot summary so the request does not create conversation checkpoints or consume its entire output budget on `reasoning_content`.

---

## The Compression API Request (§BUG-COMPRESS-TEMP — read before touching)

`call_llm_for_summary()` builds its **own** request payload and posts it
directly through `HttpSession`. It does **not** pass through
`LLMClient::run_agent_cycle()`, which means none of the provider-plugin
request shaping the main chat path gets (`clamp_temperature`,
`mutate_chat_payload`) applies there automatically.

The invariant that keeps compression working:

> Every field the selected model requires — above all `temperature` —
> must be resolved through the active `ProviderPlugin` **before** it is
> written into `MessageCompressionConfig`. `Messages` is provider-agnostic
> by design and never sees the plugin.

Concretely, `LLMClient` clamps in all three places it populates the
compression config:

- Constructor, settings-loaded path
- Constructor, no-settings fallback path
- `set_config()` on model switch (re-clamped through the *new* plugin —
  a switch can cross providers)

**Why this matters (2026-08-08 incident):** the compression request used
to go out with the model row's raw temperature. Models with a fixed
server-side temperature (Kimi K3.1 `kimi-k3.1-pro*` / `k3.1-pro*`,
`kimi-for-coding*` / `k3` / `kimi-k2.7-code` = 1.0) **hard-reject** any
other value, so all 3 summary
attempts failed and the last-resort fallback silently deleted the configured safe prefix of the
context — compression "worked" only by throwing history away. The
regression test is `tests/test_auto_compress.cpp` → *"compression
request carries provider-clamped temperature"*.

If you add any new LLM call site that hand-builds a payload, apply the
same rule: clamp/mutate through the plugin, or extend the plugin
interface — never send raw model settings.

---

## Compression Prompt

The LLM is given a focused prompt to summarize the configured older portion:

```
You are a compression assistant for a coding agent conversation.

Your job is to SUMMARIZE the given older portion of a conversation. This portion
contains the main work that was done. You need to compress it into a
concise summary.

SELECTED OLDER CONVERSATION TO SUMMARIZE:
[messages converted to plain text]

Requirements:
- Maximum 500 words (~1500 tokens output)
- Focus on: key decisions made, files modified, commands run, errors encountered
- Be concise - this is a transitional summary to bridge the retained recent portion
- Output ONLY the summary text, nothing else

Format your output as:
KEY EVENTS: [bullets of what happened]
FILES: [list of files modified]
NEXT: [what needs to happen next]

Start your response with "KEY EVENTS:" and end with "NEXT:" - do not include any
prefix, suffix, or explanation. Just output the summary in the format above.
```

---

## Message Structure

### Before Compression (65 messages)
```
messages = [
    {role: "system", content: "You are a coding agent..."},       // Index 0 (kept)
    {role: "user", content: "Build an app that does X"},           // Older portion
    {role: "assistant", content: "I'll analyze the code..."},     // Older portion
    {role: "tool", content: "File contents..."},                   // Older portion
    {role: "assistant", content: "I see the issue..."},            // Older portion
    {role: "tool", content: "Bash output..."},                      // SAFE SPLIT (here)
    {role: "assistant", content: "Making changes..."},             // Retained portion (kept)
    {role: "tool", content: "Result..."},                            // Retained portion (kept)
    ... (potentially hundreds of messages)
]
```

### After Compression (80/20 default, ~15 messages)
```
messages = [
    {role: "system", content: "You are a coding agent..."},       // Kept
    {role: "user", content: "[Context compressed — the earlier    // Summary
     conversation was summarized. Summary of the removed messages:
     KEY EVENTS: ...\nFILES: ...\nNEXT: ...
     Continue the current task.]"},
    {role: "assistant", content: "Making changes..."},             // Retained portion (kept)
    {role: "tool", content: "Result..."}                            // Retained portion (kept)
]
```

### Why This Structure?

The summary rides inside a synthetic leading **user** message:
1. Strict chat templates (e.g. qwen3's jinja) require the first message
   after `system` to be a `user` message — assistant/tool-first
   histories are rejected.
2. No assistant/tool pair is emitted, so the rebuilt chain stays valid
   for every provider regardless of tool-call chaining rules.
3. The summary remains in a queryable, debuggable position at the head
   of the history.

---

## Token Management

| Setting | Default | Description |
|---------|---------|-------------|
| `compress_threshold` | 0.9 | Trigger auto-compress at 90% |
| `compress_ratio` | 0.80 | Select oldest 80% of serialized history bytes, keep recent 20%; selectable 0.50–0.90 in 0.10 steps |
| `max_compress_output` | 1500 | Max tokens in LLM summary |
| `compression_timeout` | 30 | Base seconds per LLM attempt; 3 attempts use base, 2x, 4x (default 30s/60s/120s) |

### Per-Model Context Size

Each model in the `daedalus::SettingsStore` can specify its own
`max_context_size`. This is the only way to set context size (no
global setting). See [`docs/settings.md`](settings.md) for the
`upsert_model()` API.

```cpp
#include <daedalus/settings.h>
auto& store = daedalus::SettingsStore::instance();
store.upsert_model(daedalus::ModelConfig{
    .name             = "minimax-m3",
    .host             = "https://api.minimax.io",
    .model_id         = "MiniMax-M3",
    .max_context_size = 500000,
});
```

When you set a model as default, daedalus uses that model's
`max_context_size` for the 90% compression trigger. If a model
doesn't specify `max_context_size`, a code default of 1,000,000 is used.

### Token Estimation

daedalus estimates token count using:
- General text: ~4 characters per token (rough estimate)

---

## Debug Files

Compression generates debug files in `/tmp/` for troubleshooting:

| File | Content |
|------|---------|
| `/tmp/daedalus_compress_middle.txt` | Older portion messages being compressed |

---

## Integration with Agent Loop

The compression happens in `LLMClient`:

```cpp
// In run_one_turn(), after each agent cycle:
bool at_threshold = messages_->should_compress(last_total_tokens_);
if (at_threshold || host_requested) {
    messages_->set_messages(messages);
    // Both callback values use the same local estimator. Do not substitute
    // provider-reported last_total_tokens_ here; its accounting differs.
    const size_t before_tokens = messages_->estimate_tokens();
    auto result = messages_->compress();
    if (result.outcome == CompressOutcome::Compressed) {
        messages_->replace_messages(result.compressed_json);
        messages = messages_->get_messages();
        sink_->on_compaction(before_tokens, messages_->estimate_tokens());
    } else if (result.outcome == CompressOutcome::FallbackDeleted) {
        // Context reduced WITHOUT a summary — still fires on_compaction.
        messages = messages_->get_messages();
        sink_->on_compaction(before_tokens, messages_->estimate_tokens());
    }
    iteration_count_ = 0;
    last_total_tokens_ = messages_->estimate_tokens();
    continue;  // DON'T exit to user input - continue main loop!
}
```

### Critical: Don't Exit to User Input

After compression (success or failure), the main loop MUST continue:
- `continue;` statement keeps agent running
- `iteration_count_` reset to 0
- `last_total_tokens_` reseeded from the reduced local history estimate
- Agent resumes with reduced context

### Reporting units

`on_compaction(before, after)` uses `Messages::estimate_tokens()` for both
values. `last_total_tokens_` remains provider-reported usage for threshold
checks and status statistics; mixing it with the local estimate makes host
before/after messages incomparable.

If LLM fails during compression:
- The fallback deletes the configured safe prefix (context reduced, no summary)
- `compress()` returns `CompressOutcome::FallbackDeleted`
- `on_compaction(before, after)` still fires — hosts see the reduction
- No retry is scheduled for a host-requested compress
- `continue;` still executes - main loop continues
- No exit to user input

---

## Key Differences: Agent-Triggered vs Host-Triggered vs Automatic

| Aspect | `compress_context` tool | `compress_context()` | Auto (90%) |
|--------|------------------------|----------------------|------------|
| **Who triggers** | The agent (model) | Host API call | Token threshold |
| **When it runs** | Cycle boundary | Immediate when idle, else cycle boundary | Cycle boundary |
| **Continuation** | Continue main loop | Continue main loop | Continue main loop |
| **Use case** | Agent sheds stale context proactively | Fresh start from the host | Prevent context overflow |

Both methods follow the same flow:
1. Copy the configured older portion (at safe split point), summarize via LLM
2. On success, delete the middle and rebuild with the summary
3. On failure, fall back to deleting the same configured safe prefix without a summary
4. Both reductions fire `on_compaction()`
5. Continue main loop (don't exit)

---

## Error Handling

### LLM Failure During Compression

If `call_llm_for_summary()` returns empty string after all 3 attempts:
1. The fallback deletes the configured safe prefix of `messages_` (last resort to
   prevent context overflow)
2. Context is reduced (even without summary)
3. `compress()` returns `CompressOutcome::FallbackDeleted`
4. The caller fires `on_compaction(before, after)` so host stats/UI
   reflect the reduction, and logs the fallback
5. A host-requested compress is NOT re-armed after a fallback delete
6. Main loop continues via `continue;`

If the history is too small to safely reduce (≤5 messages), `compress()`
returns `CompressOutcome::Failed` instead and the context is left
untouched.

The context is smaller even without a summary, which is acceptable per requirements.

### JSON Parse Error

If `replace_messages()` fails to parse the compressed JSON:
1. Log error: "[Messages] Failed to replace messages: {e.what()}"
2. `messages_` remains in deleted state (smaller context)
3. Main loop continues with reduced context

---

## Testing

Run message tests to verify compression:

```bash
./build/tests/daedalus_messages_tests
```

Key test cases:
- `split_messages` - verifies every 50/60/70/80/90 split and tool-safe boundaries
- `should_compress` - verifies threshold detection
- `compress` - verifies full compression flow
- `safe_split_point` - verifies split doesn't break tool call chains
- `compression request carries provider-clamped temperature`
  (`tests/test_auto_compress.cpp`) - §BUG-COMPRESS-TEMP regression:
  proves the summary request goes out with the plugin-clamped
  temperature the selected model requires, not the raw store value
