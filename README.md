# daedalus

A C++23 agent library, Icarus CLI and MonkeyByte desktop frontend.

| Component | What it is |
|-----------|------------|
| [`daedalus/`](daedalus/) | Icarus engine — `libdaedalus.a`: agent loop, LLM providers, tool registry (bash, memory, skills, todos, web, MCP…), settings store. Never touches stdio; hosts implement `AgentSink`. |
| [`icarus/`](icarus/) | Terminal host — native and Codex REPLs, a private app server for MonkeyByte, and an A2A HTTP server. |
| [`monkeybyte/`](monkeybyte/) | CLI frontend — GTK4/gtkmm code editor with a virtualized agent chat panel, WebKit previews, and an HTTP UI-automation server. |

The library distinguishes **Send**-style normal messages, which queue for the
next task, from thread-safe **Steer** messages, which inject guidance into the
active task after a complete tool-call batch. MonkeyByte exposes both from the
composer; hosts embed the behavior with
[`Agent::submit_steer_message()`](daedalus/docs/embedding.md#wiring-your-own-input-source-phase-5).

Only Icarus links Daedalus. MonkeyByte starts `icarus app-server`,
`codex app-server` or `kimi web --json` and offers all three a session-scoped
`monkeybyte` MCP server. Independent services and transports live in
`workbench/`. Icarus targets Strata, LM Studio and Ollama. See the
[app-server protocol and setup](icarus/docs/app-server.md).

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

OmniNet enables sqlite-vec by default. For a build that only needs the
standard SQLite and FTS5 features, configure with
`cmake -S . -B build -DOMNINET_ENABLE_VEC=OFF`. This applies to the shared
OmniNet build across both hosts. CMake remembers the choice in this build
tree. Use `-DOMNINET_ENABLE_VEC=ON` to enable it again.

## Install

```bash
./install.sh            # builds + installs everything to ~/.local
./install.sh /opt/foo   # or a custom prefix
```

One pass installs icarus, monkeybyte, and the library, then handles
monkeybyte's desktop integration (absolute `Exec` path in the `.desktop`
file, GSettings schema compiled into the prefix, desktop/icon cache
refresh).

## CLI setup

Configure local endpoints through Icarus. Use Codex and Kimi Code with their
own logins. See [MonkeyByte setup and shared skills](monkeybyte/README.md#cli-agents-and-desktop-access).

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
