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
- Tests that require live LLM calls use `SKIP_RETURN_CODE 77` and the
  `live-llm` label. They are skipped unless `DAEDALUS_RUN_LIVE_LLM_TESTS=1`.

### Key test files

| Test | Purpose |
|------|---------|
| `test_messages.cpp` | Message editing, compression, atomic saves and crash recovery |
| `test_minimax_sse_parser.cpp` | SSE wire format, `is_usage_only_chunk()` gate (BUG-001) |
| `test_token_usage_graceful.cpp` | Contract: missing/null `usage` JSON → tokens=0 + warning, no throw |
| `test_token_counts_sse.cpp` | Live LLM smoke test for SSE token-count path (skipped by default) |
| `test_no_content_duplicate.cpp` | Regression: streamed text must not duplicate in `content` (skipped by default) |
| `test_http_session.cpp` | HTTP session lifecycle, retries, cancellation |
| `test_llm_lifecycle_callbacks.cpp` | LLM lifecycle events and optional live callbacks |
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

## Live model tests

The `live-llm` tests use a real MiniMax model and may incur provider charges.
Configure `minimax-m2.7` and its credentials before opting in.
The environment variable below applies only to that invocation.

```bash
ctest --test-dir build -N -L live-llm
DAEDALUS_RUN_LIVE_LLM_TESTS=1 ctest --test-dir build -L live-llm --output-on-failure
```

Use deterministic fixtures for parser, transport and queue regressions.
Use live tests to check provider behavior such as token usage on the final
SSE chunk, duplicate streamed content and lifecycle callbacks. The legacy
external integration scripts are separate from this repository. The CTest
workflow above requires no external test checkout.

## Related

- [`sse_streaming.md`](sse_streaming.md) — SSE pipeline, EOF gotcha, trailer recovery, token-count graceful degradation
- [`crash_resilience.md`](crash_resilience.md) — What the crash-recovery unit tests verify
- [`embedding.md`](embedding.md) — How `AgentSink` is used in tests
- [Test target definitions](../tests/CMakeLists.txt)
