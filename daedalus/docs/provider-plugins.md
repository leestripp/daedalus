# Provider Plugins

daedalus talks to LLM providers through a **plugin system**. Each provider
(OpenAI Responses, ChatGPT-plan OAuth, MiniMax, Moonshot AI/Kimi, LM Studio,
Strata, generic OpenAI-compatible, or your own) is described by a `ProviderPlugin` that encapsulates everything that
differs between providers, while `LLMClient` remains the single engine
(retry/backoff, compression triggers, size caps, token accounting, tool
loop).

Public headers:

- `include/daedalus/ProviderPlugin.h` — the plugin interface, stream-parser
  interface, and supporting types.
- `include/daedalus/ProviderRegistry.h` — the static registry used to
  register and resolve plugins.

## How a plugin is selected

Every provider row in the settings DB has a `plugin` column
(`ProviderConfig::plugin`):

- **Empty (the default)** — auto-detect: the registry first tries the
  provider *name* as a plugin name (case-insensitive, so provider
  `"MiniMax"` matches plugin `"minimax"`), then each plugin's
  `matches(host)` hook against the provider's base URL. Unmatched
  providers fall back to the `openai-compatible` default plugin.
- **Explicit** — must name a registered plugin; wins over auto-detection.

The active plugin for a running session is logged
(`[ProviderPlugin] active plugin: ...`) and exposed to hosts via
`Agent::active_provider_plugin()`.

## Built-in plugins

| Plugin | Matches | Key behavior |
|--------|---------|--------------|
| `openai` | host containing `api.openai.com` | Native Responses `input` translation for platform API keys; buffered or streamed requests, local function tools, images, reasoning, account discovery, and normalized usage. |
| `openai-chatgpt` | explicit only | Official Sign in with ChatGPT OAuth for eligible plan accounts. Uses the same Responses codec, requires streaming and `store:false`, resolves per-request bearer tokens from owner-only credential storage, refreshes near expiry, and retries one rejected token without double rotation. Account `models[]` discovery is authoritative. |
| `openai-compatible` (default) | — (fallback) | `stream_options.include_usage` when streaming; classic SSE parser; classic error mapping. |
| `minimax` | name `minimax`, host containing `minimax` | Adds `reasoning_split: true` (§BUG-MINIMAX-105) and `stream_options.continuous_usage_stats`; static M3/M2.x context-size table. |
| `moonshot` | name `moonshot`, host containing `moonshot` or `kimi` | Forces `temperature = 1.0` for K3.1 Pro, `kimi-k2.7-code`, and the constrained Kimi Code IDs; sends `prompt_cache_key` from the agent name; static table for the pay-as-you-go platform (`api.moonshot.ai`/`api.moonshot.cn`: `kimi-k3.1-pro[-highspeed]`, `kimi-k3`, k2.x, moonshot-v1) **and** Kimi Code (`api.kimi.com`/`api.kimi.ai` `/coding/v1`: `k3.1-pro[-highspeed]`, `k3`, `k3-256k`, `kimi-for-coding[-highspeed]`). |
| `strata` | name `strata`, host containing `strata` | `requires_auth() = false`; Qwen3.8-Flash-Next discovery is marked reasoning-capable and exposes **None / Low / High** (`High` maps to 0.1.x's `xhigh` alias). Standalone compression sends `strata_checkpoint: false` plus `chat_template_kwargs.enable_thinking: false`, preventing checkpoint retention and empty reasoning-only summaries. |
| `lmstudio` | name `lmstudio`, loopback hosts (`localhost`, `127.0.0.1`) | `requires_auth() = false`; strips extension fields (`reasoning_split`, `prompt_cache_key`, `thinking`, `reasoning_effort`) so local servers get a plain OpenAI payload, **but** forces `stream_options.include_usage` when streaming — token accounting and auto-compression depend on the usage chunk; no static model table (discovery is the source of truth). |

## The hook interface

`ProviderPlugin` (all hooks have defaults; a minimal plugin overrides only
`name()` and `default_base_url()`):

| Hook | Default | Purpose |
|------|---------|---------|
| `name()` | — (pure) | Canonical plugin name. |
| `matches(host)` | `false` | Host-URL auto-detection. |
| `default_base_url()` | — (pure) | Base URL offered when adding the provider. |
| `chat_endpoint()` / `models_endpoint()` | `/v1/chat/completions`, `/v1/models` | Endpoint paths. |
| `requires_auth()` | `true` | `false` for key-less providers (e.g. local LM Studio). |
| `bearer_token(configured)` | configured key unchanged | Resolve one request's bearer credential; OAuth plugins may refresh and return a short-lived token. |
| `refresh_bearer_token(configured, rejected)` | `false` | After a confirmed 401, obtain/reuse a replacement for the actual rejected token and allow one retry. |
| `requires_streaming()` / `uses_responses_api()` | `false` | Enforce streaming-only providers and select Responses `input` normalization instead of Chat Completions `messages`. |
| `normalize_chat_response(response)` | identity | Convert buffered provider output to the classic `choices[0].message` agent-loop shape. |
| `known_models()` | `{}` | Static model table; empty = discovery is the source of truth. |
| `context_size_for(model_id)` | `0` (unknown) | Context window lookup; consulted by `SettingsStore::get_max_context_size_for_model()` after the user-set value and before the legacy built-in map. |
| `mutate_chat_payload(payload, ctx)` | no-op | Shape the request before send (thinking switches, cache keys, stripping). `ctx` carries model id/name, provider, base URL, `cache_key` (agent name), stream flag, `one_shot` flag, temperature, the host-selected `thinking_level`, and `preserve_explicit_thinking_level` for dedicated one-shot tools with an explicit non-default level. |
| `clamp_temperature(model_id, t)` | `t` | Force model-specific sampling constraints. **Applies to BOTH request paths** — the main chat path (`LLMClient::run_agent_cycle`) and the compression summary path (LLMClient clamps before writing `MessageCompressionConfig::temperature`; see §BUG-COMPRESS-TEMP below). |
| `sanitize_history(messages)` | no-op | Enforce conversation rules before send. |
| `create_stream_parser(sink)` | `nullptr` | SSE parser for streaming requests (see below). |
| `parse_models_response(body)` | `{}` | Parse the models-endpoint dialect for discovery. |
| `classify_api_error_type(type)` | `ApiError` | Map provider error-type strings to `ErrorKind`. |
| `supported_thinking_levels(model_id)` | `{}` | Thinking levels the model honors (subset of `None`/`Low`/`High`/`Max`); hosts use it to build per-model pickers. |

The shipped `OpenAiCompatiblePlugin` implements every hook with the
library's classic generic behavior and is the recommended base class for
custom plugins.

## Thinking levels (§ThinkingLevel, 2026-08)

Hosts select a `daedalus::ThinkingLevel` (`Default`/`None`/`Low`/`High`/
`Max`) via `AgentConfig::thinking_level`. `Default` sends nothing and
keeps the provider default. Each plugin maps supported levels to its
provider's parameter inside `mutate_chat_payload()` and silently ignores
unsupported ones — the library never sends a parameter the model would
reject (Kimi answers unknown/invalid fields with HTTP 400):

| Model | Wire parameter | Supported levels |
|-------|----------------|------------------|
| `kimi-k3.1-pro[-highspeed]`, `k3.1-pro[-highspeed]` | Top-level `reasoning_effort` on both platform and Kimi Code | `Low`, `High`, `Max` (`Default` = server default: `Max` platform / `High` Kimi Code; `None` ignored — K3.1 always thinks) |
| `kimi-k3`, `k3`, `k3-*` | `reasoning_effort` (platform: `api.moonshot.*`) / legacy `thinking: {"type":"enabled","effort":...}` (Kimi Code: `api.kimi.com`) | `Low`, `High`, `Max` (`None` ignored — K3 always thinks) |
| `kimi-for-coding*` | Same host split as K3 | `Low`, `High`, `Max` (K2.8 Preview; `None` ignored) |
| `kimi-k2.5`, `kimi-k2.6` | `thinking: {"type":"disabled"}` | `None` only |
| `kimi-k2.7-code*` | — (always thinks; `disabled` is a hard error) | none |
| `MiniMax-M3` | `thinking: {"type":"disabled"}` | `None` only |
| MiniMax M2.x | — (cannot disable thinking) | none |

§K3.1 (2026-10-25): all four K3.1 Pro/Highspeed IDs have static vision and
thinking metadata, fixed `temperature = 1.0`, and a maximum context window of
**1,048,576 tokens**. Kimi Code membership tiers can cap that window at
262,144 tokens; the static value describes the model maximum, not the plan
entitlement. Changing effort invalidates prefix-cache hits, so Moonshot
recommends keeping one effort per session and starting a new session after a
change. K3.1 uses top-level `reasoning_effort` on `api.kimi.com` as well as
`api.kimi.ai`; the older `thinking.effort` branch remains scoped to existing
K3/K2.8 IDs for compatibility.

Standalone context compression does not inherit the interactive thinking
level. For Moonshot/Kimi, its one-shot payload selects `thinking.type =
"disabled"` on K2.5/K2.6 and the minimum `Low` effort on K3/K3.1 and
`kimi-for-coding` (including models whose server default is High/Max).
K2.7-code exposes no supported control, so compression sends no thinking
field for it. Normal interactive requests retain the selected level.
`ReadImageModelClient` sets `preserve_explicit_thinking_level` only for an
explicit non-default image level, allowing Moonshot's dedicated image request
to use that level instead of compression's `Low`; `Default` retains the former
one-shot behavior, and compression never sets the flag.

`Agent::supported_thinking_levels()` returns the current model's row from
this table. `SettingsStore::supported_thinking_levels_for_model()` provides the
same capability query without constructing an agent (empty when the model has
no thinking control), so host UIs
can show only valid picker entries. `Agent::set_thinking_level()` switches
the level mid-session — the payload hook reads it per request, so the
change applies from the next turn with no agent rebuild. LM Studio's
plugin strips `thinking` and `reasoning_effort` since local servers
reject unknown fields.

## Temperature clamping covers EVERY request path (§BUG-COMPRESS-TEMP)

`clamp_temperature()` is not optional garnish — for models with a fixed
server-side temperature (Kimi K3.1 `kimi-k3.1-pro*` / `k3.1-pro*`,
`kimi-for-coding*` / `k3` / `kimi-k2.7-code` = 1.0) any other value is a **hard API error**. There are two request
paths and both must clamp:

| Path | Where the clamp happens |
|------|-------------------------|
| Main chat | `LLMClient::run_agent_cycle()` applies `plugin_->clamp_temperature()` when building the payload. |
| Compression summary | `Messages::call_llm_for_summary()` builds its own payload and never sees the plugin — so `LLMClient` (constructor **and** `set_config()`) pre-clamps the value it writes into `MessageCompressionConfig::temperature`. |

The compression path once skipped the clamp (§BUG-COMPRESS-TEMP,
2026-08-08): every summary request was rejected, all 3 retries failed,
and the last-resort fallback silently deleted ~70% of the context. The
regression test lives in `tests/test_auto_compress.cpp`
("compression request carries provider-clamped temperature"). If you add
a new LLM call site that builds its own payload, route its temperature
through `clamp_temperature()` the same way — or extend the plugin
interface instead of bypassing it.


## Streaming parsers

`ProviderStreamParser` reassembles one provider's SSE chunk dialect into
the standard non-streaming message shape the pipeline consumes
(`synthesized_message()`), plus `final_event()` (usage/finish_reason),
`accumulated_tool_calls()`, and `had_text_deltas()`.

The tree ships one parser, `MiniMaxSseParser` (internal), which handles
the plain OpenAI delta dialect plus whole-object tool-call chunks,
`audio_content`, usage-only trailer chunks, and `reasoning_content`
accumulation (Kimi requires `reasoning_content` to round-trip in history
during multi-step tool calling). All built-in plugins currently return it
from `create_stream_parser()`; plugins for a genuinely different wire
format supply their own implementation.

Inline `<think>...</think>` blocks that some models embed in `content`
(qwen3-family, MiniMax without honored `reasoning_split`, deepseek-style)
are stripped before text reaches the sink or history by the stream-safe
`ThinkTagFilter` (§ThinkTagFilter; chunk-split tags and stray closers
included). Reasoning sent as the `reasoning_content` field is unaffected.

## Writing a custom plugin

```cpp
#include <daedalus/ProviderPlugin.h>
#include <daedalus/ProviderRegistry.h>

class MyProviderPlugin : public daedalus::ProviderPlugin {
public:
    std::string name() const override { return "my-provider"; }
    std::string default_base_url() const override { return "https://api.example.com"; }
    bool matches(std::string_view host) const override {
        return host.find("example.com") != std::string_view::npos;
    }
    int64_t context_size_for(std::string_view model_id) const override {
        if (model_id == "my-model") return 128000;
        return 0;
    }
    void mutate_chat_payload(nlohmann::json& payload,
                             const daedalus::ProviderChatContext& ctx) const override {
        if (ctx.stream) payload["stream_options"] = {{"include_usage", true}};
    }
};

// Register once at host startup (replaces any plugin with the same name):
daedalus::ProviderRegistry::register_plugin(std::make_shared<MyProviderPlugin>());
```

From then on, any provider row named `my-provider` or pointing at a
matching host uses the plugin's hooks; setting the row's `plugin` column
explicitly also works.

Escape hatch: if a provider can't fit the hooks at all (e.g. a non-OpenAI
wire format like Anthropic `/v1/messages`), its plugin overrides the
parser + payload hooks to translate both directions rather than forking
`LLMClient`.

## Context caching (§ContextCache, 2026-07)

All three built-in providers support **server-side prompt caching**, but
with different mechanics. The library's job is to (a) keep the request
prefix byte-stable and (b) report cache hits; no provider needs explicit
cache management for an agent loop.

| Provider | Mechanism | What the library sends | Hit reporting |
|----------|-----------|------------------------|---------------|
| OpenAI Responses / ChatGPT | Automatic prefix caching with a routing hint, not a guaranteed hit. | Main chat sends `prompt_cache_key` (base64url SHA-256 of workspace, agent, session and model when an agent or session is set). No retention override. | `usage.input_tokens_details.cached_tokens` normalized to `prompt_tokens_details.cached_tokens`; `AgentStats::cache_status` distinguishes unavailable from reported zero. |
| MiniMax | **Automatic** prefix cache (≥ 512 input tokens; prefix order tools → system → messages; load-adjusted expiry). Cache reads bill at ~0.1× input. | Nothing extra — eligibility is automatic. | `usage.prompt_tokens_details.cached_tokens` |
| Moonshot / Kimi | Automatic cache-hit/miss pricing + **cache affinity key**. On the Kimi Code Plan endpoint (`api.kimi.com/coding`) `prompt_cache_key` is *required* for good hit rates; use a stable per-session value that survives resume. | `prompt_cache_key` = agent name, falling back to `AgentConfig::session_id` (MoonshotPlugin). | top-level `usage.cached_tokens` |
| LM Studio (local) | Engine-level KV reuse (llama.cpp/MLX) for shared prefixes. No billing — the win is prefill latency. | Nothing extra (plugin strips extension fields); `stream_options.include_usage` **is** sent so token counts flow. | Cache hits not reported; prompt/completion/total tokens are |

Both usage shapes are folded into `AgentStats::cached_tokens` (and the
CLI `/stats` + `/usage` displays) by
`context_status::extract_cached_tokens()` (`src/api/ContextStatus.h`).

### Prefix-stability rules the library enforces

A cache match ends at the **first differing byte**, so anything that
changes per iteration must live at the very end of the request:

- The composed system prompt (`SystemPromptBuilder::compose`) is
  **byte-static for the whole session** — no token counters, no clocks.
- The per-iteration *Context Status* block (token usage, iteration
  counter, current time, last-turn cache-hit count) is carried as a
  **transient trailing system message** (`context_status::
  upsert_context_status_message`), replaced every iteration. Legacy
  sessions with the block embedded in the system message are cleaned
  automatically on the next turn.
- Tool definitions and message history are append-only within a turn,
  so turn N+1's request shares its entire prefix with turn N.
- The **Session Memory** section — the most volatile part of the
  prompt — is emitted **last** in `compose()` (§ContextCache follow-up,
  2026-08-02), so the byte-static mandatory sections (`# State Machine`,
  `# Reserved Agent Directories`) stay inside the cacheable prefix
  regardless of memory churn. Its stats counters
  (`Sessions: N | Builds: M | …`) are likewise emitted at the end of the
  memory dump. Hosts that surface memory through their own trailing
  message can drop the section entirely with
  `AgentConfig::memory_in_prompt = false`.
- Mid-session tool-surface changes (MCP connect/disconnect, tool
  enable/disable) mutate the `tools` array, which precedes the system
  message in prefix order — they invalidate the whole cache for the
  rest of the session. This is inherent to the protocol, so **batch
  such toggles at session start** whenever possible.

### Best settings per provider

- **MiniMax**: nothing to configure. Keep ≥ 512 tokens of stable prefix
  (the tool schema alone usually qualifies). Explicit `cache_control`
  breakpoints exist only on MiniMax's Anthropic-compatible endpoint —
  deliberately unused (we speak the OpenAI-compatible protocol).
- **Moonshot / Kimi**: set a stable agent name or `session_id`; both
  flow into `prompt_cache_key`. The platform's explicit Context Cache
  API (`/v1/caching`, per-minute storage billing) targets static
  document sets and is deliberately unused.
- **LM Studio**: keep one model loaded (disable idle-evict / "auto
  unload"), avoid engine/model switching mid-session. Cache reuse shows
  up as a prompt-processing speedup in the server log from the second
  turn onward. Note: some hybrid-architecture models (e.g. Qwen3.5-35B
  on the MLX engine) have broken KV reuse upstream — verify with the
  server logs if prefill time never drops.

## CLI / TUI surface

- `/providers` shows each provider's effective plugin (`(auto: X)` when
  auto-detected).
- `/provider-add NAME HOST KEY [PLUGIN]` — `PLUGIN` optional; use `-` as
  the key for auth-less providers (e.g. LM Studio).
- The settings TUI provider editor has a `plugin` field (blank = auto)
  and validates explicit values against the registry.

## Tests

- `tests/test_provider_plugin_registry.cpp` — registration, lookup,
  host auto-detect, fallback.
- `tests/test_provider_minimax_plugin.cpp` — payload quirks, model table,
  parser.
- `tests/test_provider_moonshot_plugin.cpp` — temperature clamp,
  `prompt_cache_key`, `reasoning_content` round-trip.
- `tests/test_provider_lmstudio_plugin.cpp` — no-auth, payload stripping.
- `tests/test_provider_settings_migration.cpp` — schema v5 `plugin`
  column migration.
