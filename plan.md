# OpenAI / ChatGPT Plus provider — CODE COMPLETE; LIVE SIGN-IN PENDING

## Implementation status — 2026-12-12

The native provider, official OAuth flow, shared account/model provisioning,
MonkeyByte settings UI, and Icarus commands are implemented and installed under
`/home/daedalus/.local`. Installed Icarus and MonkeyByte SHA-256 hashes match
the verified build outputs; Lee's running MonkeyByte process was not restarted.

Verification: full build passed; 123/123 supported CTest tests passed (three
pre-existing live-LLM tests skipped); umbrella `static_analysis` and
`git diff --check` passed. OAuth has 11 test cases / 187 assertions, including
signed JWT/JWKS validation, owner-only storage, rotating refresh, concurrent
401 refresh de-duplication, malformed responses, revocation, account isolation,
and provider-reference privacy. Responses loopback integration also proves
late image history survives translation and interrupted streams never fall
back to forbidden non-streaming requests.

**Not yet claimed:** real ChatGPT Plus consent, actual account model discovery,
or live model inference. Lee must complete OpenAI's browser consent before
those acceptance items can be checked.


## Goal and approved account path

Add a first-class OpenAI provider to Daedalus, automatically shared by MonkeyByte
and Icarus, supporting Lee's ChatGPT Plus monthly plan through OpenAI's official
**Sign in with ChatGPT** flow for open-source/local applications. Keep ordinary
OpenAI API-key authentication available through the same Responses transport.

This is deliberately **not** a Codex-client impersonation, browser-cookie,
ChatGPT-web automation, or private `backend-api` integration. Do not scrape
sessions, copy another client's identity, or use undocumented authentication.
The implementation must follow OpenAI's current public documentation:

- Overview: <https://developers.openai.com/siwc/token-sharing-open-source>
- Registration/sign-in: <https://developers.openai.com/siwc/token-sharing-open-source/sign-in>
- Accounts/refresh: <https://developers.openai.com/siwc/token-sharing-open-source/profiles-and-sessions>
- Models/inference: <https://developers.openai.com/siwc/token-sharing-open-source/models-and-inference>
- Token reference: <https://developers.openai.com/siwc/token-sharing-open-source/token-reference>
- Preview limits/errors: <https://developers.openai.com/siwc/token-sharing-open-source/preview-limitations>
  and <https://developers.openai.com/siwc/token-sharing-open-source/errors-and-recovery>

OpenAI's public Responses endpoint (`https://api.openai.com/v1/responses`) is the
only inference endpoint for this plan-sharing flow. Every plan request uses
`store:false` and `stream:true`. Models come from the signed-in account's
`/v1/models` catalogue (`models[]`, `visibility:"list"`, `slug`/`display_name`),
not a stale hard-coded entitlement list. Plus usage is subject to OpenAI's
account eligibility and shared plan limits; surface those errors faithfully.

## Scope and architecture

- [x] Add built-in OpenAI Responses providers for ChatGPT-plan OAuth and API-key
  authentication. Reuse one request/response translation implementation while
  keeping credential resolution explicit.
- [x] Extend `ProviderPlugin`/`LLMClient` only where necessary for Responses
  normalization, mandatory streaming, per-request OAuth bearer tokens, and one
  refreshed retry after a terminal token rejection. Preserve all existing
  providers' wire behavior.
- [x] Translate Daedalus system/developer, user, assistant, image, tool-call,
  and tool-result history to Responses `input` items. Translate function tools,
  reasoning effort, text deltas, function-call deltas, completion/incomplete/
  failure events, token usage, cached tokens, and terminal errors back to the
  existing agent-loop shapes.
- [x] Honor ChatGPT-plan preview restrictions: omit temperature,
  `max_output_tokens`, metadata, prompt-cache retention, previous response IDs,
  and other rejected fields. Keep Daedalus's local function tools; do not claim
  unsupported hosted tools, audio/video input, or ChatGPT conversation access.
- [x] Use account discovery as the source of truth. Add only current general
  text/code models exposed to the account, with correct context, vision, and
  reasoning metadata; exclude realtime, transcription, image-generation, and
  other incompatible specialized models from the chat-model picker.
- [x] Keep OmniNet unchanged unless a real transport bug is found. Its existing
  HTTPS/streaming/server facilities plus OpenSSL are sufficient; add no new
  third-party dependency.

## Official OAuth implementation

- [x] Implement dynamic registration with `client_id=dynamic_agent_client`,
  `agent_name_hint=Daedalus`, stable opaque `ext_agent_host_id`, scopes
  `openid profile email offline_access resource.invoke
  chatgpt.tokens.use.direct`, and resource `https://api.openai.com/v1`.
- [x] Generate fresh state, OIDC nonce, and PKCE S256 verifier/challenge per
  attempt. Start a loopback `127.0.0.1` `/auth/callback` listener before opening
  authorization. Validate callback state and issued client ID.
- [x] Exchange the authorization code at OpenAI's documented token endpoint.
  Validate the ID token signature against OpenAI JWKS, issuer, audience,
  expiry/not-before, and nonce; require `chatgpt.tokens.use.direct` before
  enabling plan inference.
- [x] Store each account's client ID, verified identity, tokens, scopes, and
  expiry in dedicated owner-only local credential storage (`0700` directory,
  atomic `0600` files), never in logs, URLs (apart from the documented
  `id_token_hint` sent only to OpenAI), source control, or chat transcripts.
  Provider rows contain only a non-secret OAuth account reference.
- [x] Serialize refresh per account, persist rotating access/refresh tokens
  together, honor `earliest_refresh_at` where supplied, refresh near expiry,
  retry one inference request after a confirmed token rejection, and implement
  documented revocation/sign-out behavior.
- [x] Preserve issued client IDs for returning sign-ins and support distinct
  provider/account registrations without combining identities or tokens.

## Browser and host UX

- [x] Add an Icarus non-interactive-entry command (and REPL discoverability) that
  begins sign-in, prints a copyable authorization URL, and accepts a completed
  loopback callback or a manually pasted final callback URL.
- [x] Add a MonkeyByte **Continue with ChatGPT** flow using the normal system
  browser, with copyable URL and manual callback fields. Do not depend on the
  embedded WebKit browser; its CAPTCHA loop was the trigger for this fallback.
- [ ] Show the verified account, connection/expiry state, model discovery,
  refresh/revoke errors, and a link to ChatGPT Settings → Usage. Never display
  access, refresh, or ID tokens.
- [x] Preserve existing provider/model settings compatibility and the currently
  running MonkeyByte GUI. Installation, once verified, goes under
  `/home/daedalus/.local`; do not restart Lee's GUI.

## Hermetic verification

- [x] Unit-test PKCE/state/nonce/callback validation, JWT/JWKS validation,
  expiring/rotating refresh, revocation, credential permissions, malformed
  responses, and account isolation using local fixtures and loopback servers.
- [x] Unit-test Responses request translation for mixed history, images,
  parallel function calls/results, reasoning levels, plan-forbidden fields,
  every relevant SSE event, usage conversion, incomplete/failed streams, and
  ChatGPT plan-specific error codes.
- [x] Unit-test account-specific `models[]` discovery and ordinary OpenAI
  `data[]` discovery, including filtering and metadata fallback.
- [x] Run all focused provider/OAuth/HTTP tests, then the complete build, full
  CTest suite, `git diff --check`, and umbrella `static_analysis`. Any failure
  is fixed before live account setup.


## Live acceptance with Lee

- [ ] Give Lee a normal-browser authorization URL and manual-callback fallback;
  he does not need to retry the embedded browser CAPTCHA.
- [ ] Complete the official consent flow for the Plus account, verify granted
  scopes without logging tokens, and confirm credentials survive an independent
  Icarus/MonkeyByte process.
- [ ] Discover the account's actual current models and show the resulting list.
  Run a minimal streamed text request against every eligible current chat model
  Lee asks to enable, recording model ID and completion status without exposing
  prompts/tokens. Do not treat model-list presence alone as proof of inference.
- [ ] Verify reasoning control, a real local function-call round trip, usage
  accounting, token refresh, and real image input on a vision-capable model.
  Exercise MonkeyByte and Icarus against the shared provider configuration.
- [ ] Update provider/user docs and `AGENTS.md`, install verified binaries under
  `/home/daedalus/.local`, compare SHA-256 hashes, and report exactly which live
  models passed or were unavailable. Preserve the running GUI.

---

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
- [x] Resolve and validate the terminal target before approval; a closed
  terminal is rejected before the Bash approval handler.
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
  without closing Lee's running GUI. Follow-up target-check fix SHA-256:
  MonkeyByte `546d349134aa58862f340472fba3df77253a8f66de4d13a78bfabdb7eb7ebd4b`;
  Icarus unchanged `edace931ee5e25efb849c9b2a56549e1268e928f0766a09be9b0e6db8ef6d0d9`.
  The existing GUI PID 94960 was preserved and must be reopened to load the fix.
- [x] Commit and push the correction.
