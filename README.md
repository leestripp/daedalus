# daedalus

A C++23 autonomous AI-agent library and its two host applications, in one
monorepo.

| Component | What it is |
|-----------|------------|
| [`daedalus/`](daedalus/) | The shared brain — `libdaedalus.a`: agent loop, LLM providers, tool registry (bash, memory, skills, todos, web, MCP…), settings store. Never touches stdio; hosts implement `AgentSink`. |
| [`icarus/`](icarus/) | Terminal host — streaming REPL with slash commands and an A2A (Agent2Agent) HTTP server mode. |
| [`monkeybyte/`](monkeybyte/) | Desktop host — GTK4/gtkmm code editor with a virtualized agent chat panel, WebKit previews, and an HTTP UI-automation server. |

The library distinguishes **Send**-style normal messages, which queue for the
next task, from thread-safe **Steer** messages, which inject guidance into the
active task after a complete tool-call batch. MonkeyByte exposes both from the
composer; hosts embed the behavior with
[`Agent::submit_steer_message()`](daedalus/docs/embedding.md#wiring-your-own-input-source-phase-5).

## Build everything

Use only the canonical `build/` tree. The top-level CMake guard rejects
version-named or experiment build directories such as `build-1.9.1/` unless
`-DDAEDALUS_ALLOW_NONCANONICAL_BUILD_DIR=ON` is explicitly supplied.

```bash
cmake -S . -B build
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure    # or: -L lib | -L cli | -L app
```

`monkeybyte` builds by default only when pkg-config finds the GTK stack
(`gtkmm-4.0`, `gtksourceview-5`, `webkitgtk-6.0`, `vte-2.91-gtk4`,
`md4c`) — override with
`-DDAEDALUS_BUILD_MONKEYBYTE=ON/OFF`; `-DDAEDALUS_BUILD_ICARUS=OFF`
skips the CLI. Install prefix defaults to `~/.local`.

## Install

```bash
./install.sh            # builds + installs everything to ~/.local
./install.sh /opt/foo   # or a custom prefix
```

One pass installs icarus, monkeybyte, and the library, then handles
monkeybyte's desktop integration (absolute `Exec` path in the `.desktop`
file, GSettings schema compiled into the prefix, desktop/icon cache
refresh).

## ChatGPT plans and OpenAI Responses

MonkeyByte and Icarus share a native OpenAI Responses provider with two
authentication modes:

- **ChatGPT plan:** OpenAI's official **Sign in with ChatGPT** OAuth flow for
  eligible accounts. In MonkeyByte open **Settings → Providers → Continue
  with ChatGPT**. In Icarus run `icarus --chatgpt-login`, or use
  `/chatgpt-login` in the REPL. The normal system browser is used; a copyable
  authorization URL and manual loopback-callback fallback are available when
  a browser CAPTCHA or redirect misbehaves. `/chatgpt` lists accounts and
  `/chatgpt-logout ACCOUNT_ID` revokes and clears local tokens.
- **OpenAI API key:** add an OpenAI provider with plugin `openai`, host
  `https://api.openai.com`, and your own platform API key. This uses paid API
  usage, not a ChatGPT subscription.

After sign-in, **Sync Models** (or the Icarus sign-in command) discovers the
models actually exposed to that account; select one in the normal model
picker. ChatGPT-plan requests always use streamed Responses with `store:
false`, retain Daedalus's local function tools and image input, and omit
unsupported preview controls. Account eligibility, shared plan limits, and
model availability remain OpenAI's decisions; the apps surface those errors
rather than treating model-list presence as a guarantee of inference.

OAuth access, refresh, and ID tokens are kept in owner-only files under the
shared Daedalus data directory's `chatgpt/` folder, with near-expiry refresh,
serialized rotation, and one retry using a replacement token after a 401.
Provider settings contain only an opaque account reference. No browser
cookies, ChatGPT web sessions, or ChatGPT conversation history are accessed.
See [OpenAI's token-sharing documentation](https://developers.openai.com/siwc/token-sharing-open-source)
for the account flow and its current preview limitations.

## Use just the library

Each subdir also builds standalone — and other CMake projects can embed
the library without any host dependencies:

```cmake
include(FetchContent)
FetchContent_Declare(daedalus
    GIT_REPOSITORY https://gitlab.com/leestripp/daedalus.git
    GIT_TAG main)
FetchContent_MakeAvailable(daedalus)   # hosts default OFF when not top-level
target_link_libraries(your_app PRIVATE daedalus)
```

## Versioning

One repo, one version stream: a release tags the whole monorepo with a
bare `x.y.z` tag, and the library, icarus, and monkeybyte all derive
their version from the same `git describe` at configure time. No
hand-maintained version files, no per-component tags.

## Documentation

Start with [AGENTS.md](AGENTS.md) (the consolidated monorepo and component
guides), then each component's `Readme.md` / `docs/`. There is only this one
root `AGENTS.md`; all active planning is consolidated in root `plan.md`.
