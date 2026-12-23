# Testing

Run these commands from the **monorepo root**. Source paths below are
relative to `daedalus/` unless they include a component name.

## Build and run

```bash
cmake -S . -B build
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

Use `ctest --test-dir build -N` to list the tests in this configuration.
CTest labels select the library (`-L lib`), Icarus (`-L cli`) or MonkeyByte
(`-L app`). Building the binaries and running CTest are separate steps.

## Unit tests

### Conventions

- Library unit tests generally use **doctest** (`#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN`).
- Test files are named `test_<component>.cpp`.
- Most tests compile into a standalone executable target named
  `daedalus_<name>_tests`.
- Targets are registered with `add_test()` in `tests/CMakeLists.txt`.
- Agent streaming tests run by default without credentials or a model server.

### Key test files

| Test | Purpose |
|------|---------|
| `test_messages.cpp` | Message editing, compression, atomic saves and crash recovery |
| `test_minimax_sse_parser.cpp` | SSE wire format, `is_usage_only_chunk()` gate (BUG-001) |
| `test_token_usage_graceful.cpp` | Contract: missing/null `usage` JSON → tokens=0 + warning, no throw |
| `test_token_counts_sse.cpp` | Exact token counts and warning behaviour for null usage |
| `test_no_content_duplicate.cpp` | Streamed text reaches the assistant sink exactly once |
| `test_http_session.cpp` | HTTP session lifecycle, retries, cancellation |
| `test_llm_lifecycle_callbacks.cpp` | Callback ordering and the no-model case |
| `test_metrics.cpp` | Token/iteration metrics accounting |

### Adding a new unit test

1. Create `tests/test_<component>.cpp` with doctest.
2. Add an `add_executable` + `add_test` block in `tests/CMakeLists.txt`.
3. Reconfigure CMake: `cmake -S . -B build`.
4. Build with `cmake --build build --target <target>`.
5. Run `ctest --test-dir build -R "^<registered_name>$" --output-on-failure`. The name in `add_test` can differ from the build target.

---

## Demo Tests

Demos under `demos/` are verified by compilation and a small number of
unit tests (e.g. `test_demos_hello_world.cpp`). For the browser demo, enable
`-DDAEDALUS_DEMO_WEBUI=ON` and build the `daedalus-webui` target. See
[the Node and Playwright smoke tests](../tests/webui/README.md) and
[the Firefox BiDi guide](webui_testing.md).

## Streaming agent tests

`tests/streaming_agent_fixture.h` runs the public agent against an OmniNet
server on a temporary loopback port. Each test has an isolated workspace
and settings directory. The server sends two text deltas and a usage trailer.
The tests check the request count, callback order, final answer and token
statistics. A null usage trailer must emit one warning and preserve the answer.

Run just these regressions from the monorepo root with

```bash
ctest --test-dir build -R 'llm_lifecycle_callbacks|token_counts_sse|no_content_duplicate' --output-on-failure
```

## Related

- [`sse_streaming.md`](sse_streaming.md) — SSE pipeline, EOF gotcha, trailer recovery, token-count graceful degradation
- [`crash_resilience.md`](crash_resilience.md) — What the crash-recovery unit tests verify
- [`embedding.md`](embedding.md) — How `AgentSink` is used in tests
- [Test target definitions](../tests/CMakeLists.txt)
