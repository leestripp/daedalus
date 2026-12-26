# MonkeyByte — Current Design

MonkeyByte is a native C++23 GTK4/gtkmm desktop AI code editor. The current
application owns the editor and presentation. Chat runs in an external
Icarus or Codex app server, Kimi Code over authenticated loopback KAP,
or OpenCode over its authenticated native session API.

For user-facing features and build instructions see [`../README.md`](../README.md).
For detailed contributor invariants and regression history see the MonkeyByte
section of [`../../AGENTS.md`](../../AGENTS.md).

## 1. Architecture

```text
Gtk::Application / MainWindow (GTK main thread)
├── AppServices
│   ├── MonkeyByte SettingsStore (monkeybyte.db)
│   ├── FileService / ProjectTypeLibrary / ThemeManager
│   └── VoiceService → ChimpFlow + PipeWire
├── Workspace tree, search, Git panel, editor, previews, terminals
├── AgentPanel → ConversationModel / ConversationView
│   ├── ChatController → AppSession → Icarus, Codex, Kimi or OpenCode child
│   └── Desktop services → private MCP relay for every CLI
├── UiControl command registry
│   ├── bridged app_ui_control tool
│   ├── GTK/D-Bus actions
│   └── loopback ControlServer
└── WebKitGTK browser/preview tabs + VTE terminal tabs
```

`AppServices` is the shared owner for application-wide services. The UI is not
an HTTP client for its own workspace operations. `http/ApiClient.*` and
`http/EventSourceClient.*` remain in the source tree for compatibility, but the
old `/api/workspace`, `/api/files/*`, `/api/chat/*`, and `/api/settings/*`
routes are not served by MonkeyByte.

### CLI agent plugins

**Current boundary.** Every desktop chat turn runs in a CLI child. MonkeyByte
owns windows, buffers, presentation and desktop actions. **Icarus alone links Daedalus.**
MonkeyByte has no Daedalus dependency. It compiles independent workbench
services, supplies the canonical workspace and presents CLI events. A missing CLI leaves
its chat unavailable. Keep the editor usable. See the [migration plan](../../plan.md).

| CLI | Transport | Desktop tools today |
|---|---|---|
| Icarus | `icarus app-server`, private JSONL | Session MCP relay |
| Codex | `codex app-server`, private JSONL | Session MCP relay |
| Kimi Code | `kimi web --json`, KAP 1.x over loopback HTTP | Session MCP relay |
| OpenCode | `opencode serve`, authenticated loopback HTTP | Session MCP configured, native model access unconfirmed |

**OpenCode (experimental, tested with 1.19.6).** Launch one child process
group in the canonical workspace with a per-process password. Serialise
startup because simultaneous discovery and history processes can contend
for the OpenCode database. Read the provider/model pairs from `/api/model`
and offer AI SDK models. The tested native session runner rejects the
`native` API type before it emits a step. Use the installed server's
`/doc` schema when checking compatibility.

Send posts `delivery=queue` to the session prompt endpoint. Steer posts
`delivery=steer` during execution. Stop uses the interrupt endpoint. Poll
durable history by sequence number and publish completed text blocks,
tool calls and token usage. Restore user and assistant text from the same
history after checking the session directory. Only /model, /help and
/status are available. Reject interactive forms that require free text.

OpenCode owns command permissions. Forward explicit permission requests
for one-time approval. In 1.19.6 an ask policy did not force a prompt for
every shell command. A connected MCP server also did not guarantee its
tools appeared in the native runner's model request. The driver supplies
process-local relay configuration and handles MCP handshakes during HTTP
requests. Treat desktop tools as unavailable until confirmed upstream.

**Driver contract.** Register one driver per CLI. Its descriptor supplies a
stable ID, executable discovery, version probe and settings schema. Launch
with an argument vector and separate stderr. The driver negotiates capabilities,
lists models, starts or resumes a session and translates send, steer, interrupt,
clear and shutdown into its protocol. Report text, tool progress, decisions,
usage, errors and one terminal outcome per turn. Keep wire IDs inside the
driver. Match permission replies to the originating request and deny unknown
requests. Never parse terminal output or replay work after a disconnect.

Settings lists CLI agents. A provider such as Strata is an Icarus configuration
detail. Scope session bindings by canonical workspace and driver ID. Keep CLI
credentials with their owner. Show only negotiated features. Switching while
idle closes the old session and revokes its desktop access before rebinding.

**CLI updates.** At launch MonkeyByte checks installed Codex, Kimi Code and OpenCode
versions in the background. It caches stable releases from the npm registry
and Kimi Code's latest-version endpoint in the user settings database for
24 hours. A popup appears only for newer releases. Use **Later** to dismiss
it or **Update** / **Update all** to install. Settings → CLI Agents has a
startup toggle and a manual check that bypasses the cache. The monorepo
installer handles Icarus.

The popup pulses a progress bar and shows elapsed time while working.
Updates run one at a time with the tool name and position in the queue.
After all updates verify, the restart reminder stays visible for three
seconds before dismissal. Failures and outstanding updates keep the panel open.

**Install and remove.** Settings → CLI Agents manages Codex, Kimi Code and OpenCode
independently and refreshes the chat picker after changes. Both actions
require confirmation. New installs target `~/.local/bin` on Linux x86-64 or
ARM64. OpenCode uses the opencode-ai npm package with a user-local prefix.
MonkeyByte appends that directory, ~/.opencode/bin and Kimi's default bin directory
to its own search path before starting threads. It leaves shell profiles alone.
Use the OpenAI GitHub release digest or Kimi's platform manifest to verify
the SHA-256 of a private download. Check the executable's version before
publishing it. Never overwrite an existing file during initial installation.

Updates require an idle chat and run sequentially as the current user.
Replace standalone user binaries in `~/.local/bin` atomically using the
same verification. For a global npm Codex or OpenCode symlink, pass the detected prefix
to npm explicitly. Other installations use the vendor update command.
Verify the installed version and restart MonkeyByte to use it in existing
sessions. Update commands and direct downloads have a 30-minute limit each.
Direct downloads retry transient failures twice and detect stalls after
120 seconds below one byte per second. The progress bar stays active through
the final installed executable version check.

Removal supports user-owned standalone binaries in the locations above
and the user-local npm Codex and OpenCode layouts. Show the exact target, switch an active
agent to Icarus before removal and keep credentials, history and settings.
For other layouts, direct the user to the original package manager.

**Desktop bridge.** Give each session a filtered tool catalog. Each CLI launches
the headless `monkeybyte --desktop-mcp` stdio relay. The relay forwards
[MCP discovery and calls](https://modelcontextprotocol.io/specification/2025-11-25/server/tools)
to one private Unix socket per session. [Codex](https://developers.openai.com/codex/mcp/)
gets a process-local configuration override. [Kimi Code](https://www.kimi.com/code/docs/en/kimi-code-cli/customization/mcp.html)
gets a private `KIMI_CODE_HOME/mcp.json` with the relay. Link the user’s
login, configuration, skills and session storage into that private directory.
The user-level MCP file is neither modified nor imported.
Icarus registers a transient stdio server through its MCP manager.
All three use `tools/list` and `tools/call`.
Pass a private session channel to the helper. Avoid global MCP configuration
and the general HTTP automation port. Validate the active session, workspace,
allowed command and arguments on every request. Exclude chat control and
diagnostics from the default agent catalog. Preserve existing Bash approval
and terminal ownership checks. Marshal widget work to GTK, bound response
sizes and wait times, and cancel pending calls on disconnect. Return structured
errors to the requesting child.

For example, call `editor_open`, then read the live selection
with `editor_selection`. `editor_replace_selection` requires the active path, revision,
start and end line and column from that read, plus replacement `text`. Check them on GTK, reject stale
or read-only targets and apply one undoable change without saving. Disk writes
cannot safely substitute for edits to a dirty buffer. Browser actions follow
the same dispatch path and remain scoped to the originating window.


## 2. UI layout and behavior

### Activity bar and sidebar

The activity bar is the only sidebar-panel switcher. Panels cover workspace,
search, Git, and settings. Sizer drags and direct width controls update panel
widths; widths are persisted in GSettings. Keyboard shortcuts and the command
palette use the same actions as visible controls. The selected activity button
is an inset rounded tile with an accent-coloured icon and symmetric 1 px
borders; keyboard focus uses a complete outline. Do not use a one-sided active
border: Adwaita adds a bottom border to focused flat buttons, which otherwise
combines with the active stripe to produce an L-shaped artifact.

### Settings

Settings replaces the editor/chat area and uses a vertical section rail beside
the active page. Each page is centred in a responsive column capped at 900 px;
the column shrinks with the available width. Shared form rows use a 220 px
label and a fixed 20 px gap rather than allowing labels to expand across the
window. Entries and dropdowns fill the remaining row width, while switches and
compact controls stay end-aligned. Keep this geometry independent of the
settings persistence and backend handlers.

For Icarus, the Models page assigns two independent roles from the shared configuration registry:
**Text / Agent Model** and **read_image Model**. The image dropdown starts with
**Same as text model**, followed by every configured provider/model pair. Model
cards show `Text` and `read_image` badges as applicable. Each role row ends
with a capability-aware thinking-level dropdown. Text edits retain the existing
per-model `agent.thinking_level.<model>` setting, synchronize with the chat
header, and apply live when that model is active. Image edits persist the
independent shared `read_image_thinking_level`. Model selectors update the
shared store immediately and use re-entrancy guards plus deferred refreshes;
changing the image role or level does not rebuild or clear the conversation. An empty or
identical effective image pair preserves Daedalus's legacy attachment route,
while a different pair uses its isolated one-shot vision client.

### Workspace and editor

`FileService` is the workspace filesystem boundary. All workspace paths must
pass through `FileService::resolve()`, which rejects `..` escapes and paths
outside the workspace. Text reads are capped at 5 MB. The workspace tree uses
GIO content classification plus a text sniff for source-like files. Binary and
media files open through the system-default application rather than being
loaded into the source editor.

The editor is GtkSourceView with tabs, dirty markers, save/save-as, line
numbers, current-line highlight, word wrap, and configurable fonts/tab width.
With no documents open, a solid editor-background surface fills the available
body and centres the prompt to open a file from the Workspace.
Markdown and HTML can open as rendered preview tabs. Fountain screenplay files
have a dedicated preview and external-tool PDF export.

The workspace tree watches for filesystem changes. Refresh logic must avoid
clobbering a dirty editor and must tolerate agent-generated changes. Search is
performed by `SearchService`, with persisted exclude patterns. Git status is
read through `GitService`. The read-only Source Control panel identifies the
current branch or detached HEAD and lists local branches and fetched
remote-tracking branches separately. Symbolic aliases such as `origin/HEAD`
are omitted. The list follows the visible panel's status poll and reflects
the clone's fetch configuration. The bottom status bar also shows the upstream branch,
incoming commits (`↓`, remote ahead), outgoing commits (`↑`, local ahead), and
the working-tree change count. Local state is polled every three seconds;
remote-tracking refs are fetched off-thread at most once a minute with a
15-second, non-interactive bound. Hovering the label explains the counts.

### Workspace types

Project types are Markdown definitions under
`$XDG_DATA_HOME/monkeybyte/project-types/`. Each type can provide an agent
prompt, detection rules, and starter templates. New workspaces can be
scaffolded from a type. Existing workspaces store an explicit type stamp in
`AGENTS.md`; otherwise detection heuristics apply. Per-model prompt bindings
remain the highest-priority prompt override.

## 3. Settings and persistence

Two stores have separate responsibilities:

| Store | Default location | Owns |
|---|---|---|
| MonkeyByte `SettingsStore` | `$XDG_DATA_HOME/monkeybyte/monkeybyte.db` | Interface/chat settings, last workspace, search excludes, disabled host tools/skills, ChimpFlow, custom prompts, model→prompt bindings |
| Workbench `SettingsStore` | `$XDG_DATA_HOME/daedalus/daedalus.db` | Providers/models, MCP servers, web-search providers, agent scalar settings, encrypted vault, brain index/mirrors |
| GSettings/dconf | Desktop settings service | Window/sidebar/editor caches and theme/window geometry |

GSettings is not the source of truth for provider, model, MCP, or ChimpFlow
configuration. Both SQLite stores use WAL and busy timeouts. Settings handlers
must use guarded load-modify-save: if loading current values fails, abort the
save rather than replacing unrelated fields with defaults.

`ModelBridge` performs the one-time legacy MonkeyByte model migration into the
Icarus provider/model registry and exposes the shared text/image role flags;
it does not maintain a second image-model registry. `McpBridge` edits Icarus MCP rows. API keys
support `${ENV_VAR}` placeholders; never print or log resolved credentials.

Icarus project state belongs under
`<workspace>/.daedalus/daedalus[-<agent>]/`, including messages, memory,
scratch, and scheduled/todo state. These directories are runtime-owned and must
not be cleaned up as ordinary project cruft.

## 4. Agent and chat lifecycle

`ChatController` drives [AppSession](../../icarus/docs/app-server.md)
on a worker and marshals events to GTK. The engine picker is idle-only.
Icarus owns the native loop, settings, tools and project transcript described
below. Codex owns its separate thread, tools, authentication and sandbox.
New Codex profiles default to Workspace write. Saved choices take precedence. The access selector stores
`codex.sandbox` globally. Full access requests `danger-full-access` and
requires a `dangerFullAccess` response on start and resume. Other modes
reject that response. OS permissions and container mounts still apply. The UI remembers its model,
advertised effort, access and command approvals separately. The idle-only
approval selector stores `codex.approval_policy` across workspaces. **Ask when
needed** sends `on-request` by default. **Never ask** sends `never` and declines
any unexpected approval request. Changing policy reopens the current thread
on the next message with the same sandbox. Clear detaches the thread binding
without deleting Codex history. Restoration checks the workspace before reuse.
A new Codex thread ID stays in memory until Codex completes a user message
or finishes a non-compaction turn. Explicit forks retain their own binding.
If the preflight read returns `-32600` with `thread not loaded` for the exact
saved ID, the desktop opens a fresh thread before sending the prompt.
Other read errors and workspace mismatches stop the request. History
restoration alone never creates a replacement or erases the binding.

`ConversationModel` is the single ordered store for user, assistant, tool,
info, and welcome rows. `ConversationView` renders that store through one
`Gtk::ListView`; its signal factory creates and binds row widgets only for the
visible/near-visible window, rather than realizing an entire restored history.
History parsing and logical-row preparation run on the history worker, followed
by one GTK-thread store splice. User messages remain complete, wrapped rows.

The transcript scroller expands inside the panel; the activity strip and
composer are separate fixed regions below it. `ConversationView` owns the only
tail-following controller. Appends and streaming updates follow only while the
user is at the tail; manual scrolling disengages following and exposes **Jump
to latest**, which restores the tail. Large history/jump positioning uses the
adjustment first so `Gtk::ListView` does not measure its way across thousands
of rows. Read-only `chat.state` control polls use a GTK-published cached
snapshot and never inspect widgets from an HTTP worker.

### Agent Chat Markdown

Assistant messages use MD4C with raw HTML disabled. GTK labels display headings,
emphasis, nested lists, task markers, quotations, rules, highlighted code,
strikethrough and HTTP, HTTPS or mail links. User messages remain literal.
Copy Text preserves the original Markdown. Completed fenced and indented
code blocks use full-width panels with syntax highlighting, a language label
and a Copy button for the code alone. Long lines scroll horizontally inside
the panel. Inline code stays in the surrounding sentence.

While streaming, a single label displays table rows. Completed replies and
history use native GTK grids with selectable, wrapping cells, column alignment
and horizontal scrolling inside the bubble. Messages exceeding 1,024 table
cells fall back to escaped text to bound GTK widget creation. Chat does not
use the document previewer.

### Agent Chat media

To show an image, PDF, audio clip or video, use local Markdown in the assistant
reply or call the session MCP tool `show_media`. It accepts a required `path`
and optional `title` and `caption`. The tool can be disabled in Settings.
For example, a reply can contain these links on separate lines.

```markdown
![Finished render](output/render.png)
![Diagram](output/diagram.svg)
[Report](output/report.pdf)
[Narration](output/voice.wav)
[Video](output/scene.webm)
```

The renderer resolves relative paths against the conversation project. Markdown
and `show_media` can display files from any project under the shared `/workspace/`
tree. The renderer checks the canonical location and also accepts
the Codex generated_images folder and MonkeyByte's workspace-specific media
cache. Explicit Markdown links such as `![Screenshot](sandbox:/mnt/data/Colour.png)`
use the decoded absolute path on the shared filesystem for live replies and
history. Images, PDFs, audio and video can reside outside the project. The file
must still exist and pass the same size and format checks. A following
full-resolution link opens the original image in the default application. Remote links, literal code examples, missing files and unsupported formats
remain text. The renderer checks canonical paths, file sizes and signatures.
Image previews accept PNG, JPEG, GIF and WebP with a compatible loader, up to
24 MiB and 48 million pixels. Audio and video files can be up to 512 MiB.
Playback depends on the system GTK media backend and codecs.

SVG files up to 24 MiB render as static images. The root element must be
recognizable within the first 16 KiB. The preview queue feeds the file to
`/usr/bin/rsvg-convert` on stdin without a base URI and limits the output
to 2048 pixels on the longest side. Use self-contained SVGs.
The **Open SVG in MonkeyByte browser** button loads a snapshot of the file
as an image in a new WebKit tab. This allows declarative animation without
running SVG scripts or fetching external resources. The default-app button
continues to open the original file.

PDFs up to 512 MiB show page one at up to 960 pixels on the longest side.
The queue uses `/usr/bin/pdftoppm` and `/usr/bin/pdfinfo` for the thumbnail,
document title and page count. If the title is absent the link caption or
filename remains. Click either the SVG or PDF preview or its header button
to open the original through GIO. The button remains available when the
renderer is missing or the document cannot be previewed.

Media cards have a distinct background and type label. Images and video scale
to the transcript width while preserving aspect ratio. The image header opens
the original file in the default application via GIO. Video shows a play overlay
on the first visible frame in the
opening 1.5 seconds, falling back to the first frame. Clicking the video
starts, pauses or resumes playback. After the clip ends, clicking it replays
from the beginning. One asynchronous queue
per transcript runs local FFmpeg poster and duration probes serially.

Audio cards have a circular play, pause and replay button, a seek slider,
elapsed and total time, and a volume control. Only clicking play starts
`/usr/bin/mpv`, without a window. The player uses a private socket pair for
commands and progress events. The child gets only the selected local file,
with its demuxer specified, external references, scripts and user configuration
disabled. Decoder failures leave the card available for retry or opening
in the default app. Keep audio out of GTK's in-process decoder because
GStreamer 1.28.2 can abort the application on ordinary MP3s.

Video uses native GTK media controls with a metadata-only stream while idle.
One ChatPlayer serves both audio and video throughout the transcript.
Starting a clip releases the previous playback stream, leaves a still in the
bound video row and opens the selected file with its own duration.
Before video playback, apply the row's volume explicitly, even at GTK's default
100%. Otherwise GStreamer can inherit a lower saved mixer level while the
slider still shows 100%.
Recycling the row or clearing the workspace stops playback. ChimpFlow speech
remains independent. The command-line drivers never own GTK widgets.

Codex completion events can supply generated images, MCP content, dynamic tool
output and function results. Settings → Agent → Show images Codex inspects
also enables intermediate image views. The default is off. Files referenced only
by opaque IDs cannot be previewed without a local source. The session worker
caches supported base64 payloads by hash under
`$XDG_CACHE_HOME/monkeybyte/chat-media/<workspace-hash>/` with a 16 MiB encoded
limit per payload and a 128 MiB per-workspace budget. A full cache refuses new
payloads. Each message presents up to eight media references. Repeated paths
within a turn use the caption instead of another preview.

History uses the same projection as completed replies. Codex can replay
retained media items and completed MonkeyByte show_media calls. Icarus and
Kimi restore message text, so include the tool's returned `historyMarkdown`
in the final reply for replay. Files must still be available.
Codex plan snapshots and agent activity update one card per plan or agent.
MCP app UI descriptors refer to a separate interactive resource and require
a sandboxed app host. Experimental realtime audio uses a separate session
and audio chunks. Neither is treated as an inline file or executed by the
preview renderer.

### Session lifecycle

The Icarus session is rebuilt when relevant provider/model, MCP, prompt,
skill, tool policy, or validation settings change. The worker → verifier
supervisor is controlled by **Settings → Agent → Validation step** (default off),
persisted as Daedalus's shared `verification_enabled` preference. Both roles use
the selected model, tools, and shared transcript. A rebuild normally preserves the persisted
conversation. The clear button wipes the active workspace's
persisted transcript and crash/temp mirrors. Workspace changes cancel and join
the old agent, clear the visible model, and preserve that workspace's persisted
session for the next visit.

### Icarus input queue and cancellation

Users may continue typing while a turn runs. Submitted messages are FIFO. The
Icarus server pairs submissions with `run_one_turn()` and must account for Daedalus's
queue-join behavior: messages accumulated before a dispatch can be joined into
one model input, with image attachments concatenated and origin metadata
retained. Never leave an idle submission without a driving turn.

The composer has separate **Send** and **Steer** buttons. Send always uses the
normal FIFO above, including during validation and background waits; it is
never submitted to the verifier. Steer uses the Send highlight from submission until completion,
failure or cancellation. The microphone fills the input height. The desktop
buffers guidance while the CLI starts and forwards it once the session accepts
controls. Icarus accepts guidance during verification and routes it to `Agent::submit_steer_message()` via its synchronized queue. Daedalus
injects them before the next worker model cycle, only after the current complete
assistant tool-call batch and every matching result are committed. It never
injects inside per-tool execution/cleanup or between results in a multi-tool
batch. The worker includes `pending_steer_count()` in its final drain check,
closing the submission-vs-Idle race.

Background completions use the same safe steer boundary and never suspend a
turn. The initial `execute_bash` card remains pending in its original position;
`AgentSink::on_background_process_completed()` updates that same card with the
final process result. The original transcript tool result is finalized in
place too, followed by a short completion notification. A completion after
`Done` starts a fresh worker turn, while a new Send always follows the ordinary
FIFO immediately—there is no background `ChatState::Waiting` and no withheld
stop-tool summary. Verifier text is internal and never appears as chat output;
the strip shows generic `Validating…` activity instead. Cancellation and
terminal errors clear uninjected user steers but retain process completions so
their placeholders can be finalized; normal queued sends retain their existing
semantics.

Stop cancels the current turn and clears later queued user intent. Cancellation
still emits tool results for any interrupted tool-call
chain. Error, completion, and queued-turn transitions are delivered through
Icarus’s `AgentSink` and forwarded to MonkeyByte as app-server events.

### Composer and CLI selection

Settings → CLI Agents and the chat header select the same engine. Only
Icarus, Codex and Kimi Code are selectable. Local model servers belong to
Icarus. Only Codex shows a separate sandbox selector. Every CLI has an
approval dropdown, disabled during turns. Each CLI remembers its own choice
across workspaces and applies it on the next message. Icarus uses Ask for
approval or Auto-approve for commands and terminal input (`agent.auto_approve`).
Vault calls prompt unless Icarus Auto-approve, Kimi Never ask or Codex
Never ask is selected. Codex read-only blocks store, edit and delete.

Type `/` at the start of the composer to filter commands for the active CLI.
Use Up/Down to select, Tab to complete, Enter or a click to run, and Escape
to dismiss. Shift+Enter inserts a newline. Send recognises whole commands
with optional trailing whitespace. Paths and unknown slash text pass through.
The catalog lives in `workbench/include/workbench/ChatCommands.h`.

| Command | Behaviour |
| --- | --- |
| `/help` | Show commands for this engine |
| `/status` | Show model, conversation counts and available token, quota or Icarus tool statistics |
| `/model` | List models and open the idle model picker |
| `/skills` | Read the Icarus catalog, Codex `skills/list` or Kimi session skills |
| `/compact` | Run `icarus/compress`, Codex `thread/compact/start` or Kimi `:compact` |
| `/fork` | Copy the conversation and continue on the new CLI branch. Files stay shared |
| `/review` | Inspect uncommitted changes using Codex inline review or an Icarus review prompt. Unavailable on Kimi |

Commands can open or resume the CLI after a restart. Only branch identifiers
are saved in desktop settings. Send preserves command order between queued
prompts. Steer targets the active turn. Guidance arriving during manual
compaction waits for the following turn. Dictation edits the composer only.
Streaming bubbles keep the same caret glyph during both blink phases.

### Kimi Agent Protocol

Use [Kimi’s local server](https://www.kimi.com/code/docs/en/kimi-code-cli/reference/kimi-command.html)
with `kimi web --json --host 127.0.0.1 --port 0`. Accept only loopback
startup origins and KAP 1.x. Keep the ephemeral bearer token in process
memory. Disable proxies and redirects. The CLI child owns the HTTP listener.
Use `/models` and the configured default for model-specific thinking controls.
Bind sessions to the canonical workspace. Restore history through paginated
turns. Send `kimi.permission_mode` as `agent_config.permission_mode` on creation
and profile updates. [Kimi permission modes](https://moonshotai.github.io/kimi-code/en/guides/interaction.html)
are Always ask (`manual`, default), Ask when needed (`yolo`, routine actions
approved) and Never ask (`auto`, unattended tool approvals). Forward any
remaining decisions to the user.
Poll `:wait` and read in-flight turn snapshots for text and tool progress.
After `/prompts` acknowledges a request, wait for its new turn ordinal before
reporting completion: immediately after compaction, the idle session and last
completed outcome can still describe the compaction itself. Run manual compaction
through `:compact` and report that history was summarized and the conversation can
continue, without token counts. Deliver corrections through `/steer`, including
continuation turns, and Stop through `:cancel`. Cancel or dismiss unsupported
interactions. The desktop
MCP relay remains private and active only during an authorized turn.

### Icarus tool policy and safety

MonkeyByte brokers `app_ui_control`, `web_fetch`, `web_search`, `brain` and
`vault` for all three CLIs. Icarus supplies `execute_bash` and disables
its standalone service equivalents in desktop sessions. The vault broker
supports list, exists, metadata, store (create or replace), edit (merge),
get (all decrypted fields), delete and check (HTTPS HEAD with the stored
API key and URL, no redirects, status only). Use encrypted fields for
secrets. Names and descriptions are plaintext. Tool arguments and results
may be retained in transcripts or sent to the model provider.
The broker does not isolate processes
running with the user's filesystem privileges. Configured MCP tools
appear as `mcp__<server>__<tool>`. Settings → Agent controls disabled tools,
skills, and MCP servers. Its **Context Compression** slider selects 50–90% of
old history to summarize in 10% steps (default 80%); the shared Daedalus setting
is also available in icarus as a dropdown. The **Second Brain** section edits
the shared absolute Markdown directory, with a folder picker and immediate
persistence. The next brain operation uses and reindexes that directory; notes
are not moved automatically. The additional Icarus MCP switch governs user-configured servers.
The desktop server has its own per-tool controls.

Bash approval is interactive unless auto-approve or a command-specific session
approval applies. Auto-approve is not a sandbox. Web results and fetched pages
are untrusted content. `browser.eval` executes agent-provided JavaScript in the
selected tab and therefore inherits that tab's authenticated web authority.

### Conversation goals

The New goal field stays above the scrolling cards. Start goal is available
when there is no unfinished goal. Add to queue schedules a follow-up. Each
current or queued goal has an inline editor with its own objective field.
Supported limits have a separate numeric field in the current goal card.

The Goals button, `/goal` and `/goals` open the same manager.
`/goal edit` expands the current editor. The strip and card show remaining
tokens for budgeted goals. Use Remove token limit to clear that budget. Icarus publishes the current
goal when the session opens and as goal tools run. Refresh stays available
during native turns and requests the last published snapshot. The header strip shows the last reported status and objective. Stop
interrupts the running turn through the current driver's cancellation path.
Refresh checks what the engine retained. Clear archives the current goal,
leaving the queue idle. Replacing, clearing and removing via the composer or
manager prompt for confirmation. The manager resets on workspace, engine and
branch changes. See the [command reference](../../icarus/docs/cli.md#goals).

| Engine | State and execution | Limits exposed to the manager |
|---|---|---|
| Icarus | `icarus/goal`, `icarus/goals` and one `icarus/drain` per pending step | Tokens, elapsed seconds and turns |
| Codex | `thread/goal/get`, `set`, `clear`, update and clear notifications. Adopt the server-started turn ID for output, approvals, steering and cancellation. | Tokens |
| Kimi Code | KAP session profile and authenticated WebSocket subscription for main-agent snapshots. Create sends one initial prompt. Resume adopts Kimi's continuation. | The profile API has no direct budget control. |

Kimi Code 2.10.1 can remove the objective on completion. Require a successful
`UpdateGoal` decision with status `complete` before treating a disappeared
goal as finished. A missing snapshot alone cannot trigger follow-ups. Kimi
requires libcurl with WebSocket support for goal controls. Use Update to keep
progress, or Clear followed by Start goal to replace an unfinished Kimi goal.

Workbench stores external queues and locally observed history under
`<workspace>/.daedalus/goals/<engine>/<thread-id>.json`. The remote engine
remains authoritative for its current goal. A new thread starts with its
own queue. The manager lists one conversation at a time. Queue entries are
plain objectives and use default budgets. History captures what the host
observed and does not reconstruct goals from old chat messages.

## 5. Browser, previews, and terminals

WebKitGTK browser tabs support navigation, arbitrary JavaScript-rendered pages,
local/remote URLs, device viewport presets, rotation/fit-to-window, console
capture, link listing, JavaScript evaluation, file upload, and closing/listing
tabs. Browser tabs are ephemeral and are not persisted as workspace files.

`editor.open_as` opens Markdown/HTML in a **custom read-only preview viewer**.
These previews are a separate tab type, not browser tabs: they do not appear in
`browser.list` and cannot be driven by `browser.navigate`, `browser.read`,
`browser.eval`, `browser.links`, `browser.console`, `browser.upload`,
`browser.device`, or `browser.close`. Use `browser.open` when the agent
needs `browser.*` control.

Long URLs must be ellipsized in the tab header. Console forwarding is batched
and size-bounded to prevent WebKit IPC or a chatty page from flooding the GTK
main thread. Preview rendering escapes untrusted content before converting it
to Pango markup or HTML. Popup creation uses the WebKitGTK 6 `related-view`
property and the `create` signal.

The document tab-bar menu also creates GTK4 VTE terminal tabs. Each
`TerminalPage` owns one `VteTerminal`, PTY, asynchronous shell spawn, and
cancellable. The shell comes from `$SHELL`, then the account passwd entry,
then `/bin/sh` as the last fallback, and starts in the current workspace root.
Using the account login shell preserves its normal prompt and completion;
Bash completion requires the container's `bash-completion` package. Numbered
terminal tabs have independent child
processes, cwd, input/output, and scrollback. Closing a page removes its VTE
widget, closes the PTY, and sends SIGHUP to the child; VTE watches and reaps
it. Terminal tabs are ephemeral and have no file path, persistence, dirty
state, save/delete action, or Explorer reveal/copy-path action.

Agent-controlled terminals use the same `TerminalPage`, but only tabs created
by `terminal.open` carry the agent-controllable ownership bit and an **Agent
Terminal N** label. They have stable `terminal-N` ids for the lifetime of the
window; ids are never reused. `terminal.list`, `terminal.read`,
`terminal.screenshot`, and `terminal.close` reject user-opened tabs even when
their ids are guessed. Terminal sessions persist across control calls (shell
state, cwd, processes, and scrollback), but remain ephemeral across app
restarts. `terminal.read` returns at most `max_chars` Unicode characters from
the end of the scrollback (default 12,000, maximum 50,000).

`terminal.send {id,input}` is command execution, not harmless UI automation,
so desktop Icarus requests use the same auto-approve setting as Bash.
Otherwise the desktop asks for the exact input. A loopback HTTP caller
cannot inherit Icarus auto-approval. Approval
runs on the agent/HTTP worker while GTK remains free; the target and ownership
are checked before the approval policy runs and revalidated after the decision,
immediately before writing to the PTY. A closed/replaced terminal is rejected
without an approval prompt. A
main-thread D-Bus invocation is denied rather than deadlocking or skipping the
approval policy. Input is exact: include `\n` when Enter is wanted. These
controls do not replace `execute_bash` and provide no way around its
protections.

## 6. Unified UI control

`UiControl` is the single command registry used by the agent, D-Bus/GActions,
and local HTTP automation. Calls from non-GTK threads are marshalled through
`Glib::signal_idle` and block until the main thread returns JSON.

Current commands are:

| Group | Commands |
|---|---|
| Layout | `sizer.begin`, `sizer.delta`, `sizer.end`, `panel.width`, `panel.switch` |
| Editor | `editor.open`, `editor.open_as`, `editor.selection`, `editor.replace_selection` |
| Browser | `browser.open`, `browser.navigate`, `browser.read`, `browser.eval`, `browser.links`, `browser.console`, `browser.upload`, `browser.device`, `browser.list`, `browser.close` |
| Terminal | `terminal.list`, `terminal.open`, `terminal.read`, `terminal.screenshot`, `terminal.close`; `terminal.send` uses Bash approval policy |
| Introspection/testing | `app.geometry`, `app.measure`, `app.screenshot`, `app.themeprobe`, `app.widgettree`, `app.commands` |
| Chat | `chat.engine`, `chat.state`, `chat.send`, `chat.steer`, `chat.cancel` |

Argument details live beside each registration in `ui/MainWindow.cpp` and in
`app.commands`. Commands return structured JSON, normally `{"ok": ...}` or
`{"error": ...}`. Browser evaluation is asynchronous at the WebKit boundary but
presented through the same command result contract.

`app.screenshot` and `terminal.screenshot` delegate to `ui/WindowScreenshot`,
which snapshots a window's or terminal page's direct children into fresh render
nodes before rendering a PNG. They do not depend on a `GtkWidgetPaintable`
cached frame, so repeated captures work with VTE terminal tabs and after those
tabs close. Terminal capture activates only the selected agent-owned page and
uses its containing window's renderer.

`browser.device` exposes the 📱 menu's responsive-testing state. With no
action it returns all presets (stable `id`, menu `label`, dimensions, and
`mobile` UA flag) plus `current`. `{preset:"iphone-14-15"}` selects a
preset; add `rotate:true` to swap its dimensions. `{rotate:true}` without
a preset rotates the current fixed size, and `{fit:true}` restores the
allocated tab size. Actions return the selected dimensions and rotation
state. Preset selection and rotation reload the page, as the menu does, so
UA-sniffing sites see the updated User-Agent. The actual viewport can then
be verified with `browser.eval` using `window.innerWidth` and
`window.innerHeight`.

### Loopback HTTP control server

`ControlServer` binds **127.0.0.1 only**, default port **17878**. Set
`MONKEYBYTE_CONTROL_PORT` to choose another port or `0` to disable it. A port
conflict logs a warning and leaves the application running without the server;
it must not abort a secondary instance.

The complete HTTP API is:

| Method | Path | Behavior |
|---|---|---|
| `GET` | `/api/ui/geometry` | Execute `app.geometry` |
| `GET` | `/api/ui/commands` | Execute `app.commands` |
| `POST` | `/api/ui/control` | Body `{"command":"name","args":{...}}`; execute on the GTK main thread unless explicitly registered as a thread-safe read-only snapshot |

Example:

```bash
curl -s http://127.0.0.1:17878/api/ui/commands
curl -s -X POST http://127.0.0.1:17878/api/ui/control \
  -H 'Content-Type: application/json' \
  -d '{"command":"panel.switch","args":{"panel":0}}'
```

There is no authentication. Never expose this listener on a non-loopback
address. No other MonkeyByte workspace/chat/settings REST endpoints exist.

## 7. Voice and audio

ChimpFlow is optional and loopback-only (`localhost`, `127.0.0.1`, or `[::1]`).
It supplies local TTS and STT through dedicated `tts` + `stt` credentials. An
empty key field resolves `CHIMPFLOW_KEY` at request time. Voice support is
opt-in. Discovery uses `GET /v1/voices?model=<selected-model>`; changing the
TTS model refreshes its voices and discards a saved voice that is unavailable
for that model. A stale saved model falls back to the first discovered model.

Settings pages own their actions and feedback. In **Settings → ChimpFlow**,
the draft stays in the form across tab changes. A dot in the navigation and
an enabled **Save & Reload ChimpFlow** button indicate that the form differs
from the loaded voice settings. Validation failures remain on the page for
correction. Saving writes the settings and reloads MonkeyByte’s voice service.
Discovery and preview operate on the draft without persisting it.

PipeWorker capture/playback and ChimpFlow network calls run on worker threads;
`VoiceService` public operations and widget callbacks remain on the UI thread.
`Glib::Dispatcher` returns results to GTK and generation counters suppress stale
completion. Exceptions are contained per utterance/operation.

PipeWire event tables have static lifetime because `pw_stream_new_simple()`
retains their pointers. Streams are destroyed under the thread-loop lock and
unlocked before stopping/joining the loop. Playback completion is based on the
`drained` event.

ChimpFlow normalizes generated speech; MonkeyByte does not apply a second
loudness pass. The Agent header's speaker popover controls live linear playback
gain for both read-aloud and voice previews: 100% is unity gain and leaves the
decoded samples unchanged. On first streaming, playback sets the PipeWire
stream scalar (`SPA_PROP_volume`) to 1.0 once. This preserves mixer channel
levels, mute and device volume. When diagnosing quiet playback, inspect
`pw-cli enum-params <speech-node-id> Props` during speech. Check both
`volume` and `channelVolumes`. A scalar of 0.25 costs 12 dB even when
`wpctl get-volume` reports 1.00.

Mute sets gain to zero and unmute restores the last
audible level. `io.github.monkeybyte.chat playback-volume` is loaded at startup
and saved by the window close handler.
Read-aloud queues complete assistant sentences in order as soon as punctuation
arrives, even at the end of a streaming delta. A trailing period after a digit
waits for the next character or bubble close so a version such as `0.16.1`
or a decimal stays in one utterance. Bubble close flushes only the
unspoken remainder. Complete `tell_user` messages go straight to the same queue.
Restored history, user messages, tool cards and status notices are not spoken.
Recording, Stop and workspace changes interrupt playback, discard queued
sentences and silence the rest of the interrupted reply. A new turn or a
submitted Steer resumes narration even within the same CLI turn. If PipeWire
fails to report completion within the clip duration plus five seconds,
MonkeyByte reports the timeout and advances to the next sentence.
Stop remains available while narration drains after generation ends.
Dictation inserts text at the input cursor for review and never auto-sends.
The microphone, record, synchronizing, and three playback-volume states use
app-owned `mb-*-symbolic.svg` assets under `data/icons`, resolved through the
icon search path registered at startup. Do not replace them with Adwaita or
other host-theme names: minimal containers do not necessarily ship those
themes. Every symbolic control icon must remain in the app-private set so it
recolours with the active CSS foreground without a host package dependency.

## 8. Threading and error containment

- GTK objects are main-thread-only. Use `Glib::Dispatcher` or the `UiControl`
  main-thread marshaller at every worker-to-UI boundary.
- Marshal CLI events to GTK and keep protocol I/O on a worker.
- OmniNet control handlers and voice/network workers catch exceptions and
  return structured errors rather than terminating the process.
- Long-running work uses `std::jthread`/stop tokens where available. Shutdown
  cancels work before destroying owning services.
- Settings and agent operations must not leave partially applied state after a
  failed load or save.
- Exceptions from one chat turn, one browser operation, or one voice utterance
  must not terminate the application.

## 9. Multiple instances and workspace changes

MonkeyByte is non-unique: separate instances can edit separate workspaces.
Settings databases and dconf tolerate multiple processes. Only the first
instance normally owns control port 17878. Running two agents on the same
workspace is unsupported because they share `.daedalus/` state. A temporary
working directory and unique control port are NOT sufficient live-test
isolation: shared settings can restore the user's last workspace. Automated
instances must isolate their settings home, select an explicit temporary
workspace, and verify that workspace before any `chat.send`.

Changing workspace cancels any in-flight agent turn before replacing
workspace/agent state. Never retarget `FileService` or the chat controller
while a turn can still access the old workspace.

## 10. Tests and verification

Tests are an assert-based C++ runner in `tests/test_main.cpp`, registered with
CTest. They cover services and non-interactive UI logic. `conversation_view_tests`
adds real-Xvfb coverage for 3,000-row virtualization, tail following, manual
scroll/jump, complete user/streaming rows, tool updates, workspace reset, and
transcript/activity/composer geometry, using `tests/run_with_xvfb.sh` to own the
display lifetime.

2026-12-03 agent-UI acceptance evidence (private Xvfb, isolated home/workspace):
43/43 scripted UI-control checks passed across a 3,000-row restore, 12 workspace
switches, clear-during-load, and chat scroll/latest/top commands. Control-plane
latency was p95 1.67 ms / worst 1.91 ms for `chat.state`; geometry was p95
0.58 ms / worst 0.74 ms. The restored 3,000-row conversation bound 3 row
widgets, and `conversation_view_tests`, `unit_tests`, and the
`static_analysis` target passed.

From the monorepo root:

```bash
cmake -S . -B build
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

For UI changes also exercise the real application, `app_ui_control`, browser
rendering, resize/sizer behavior, and both light/dark themes. For voice changes
verify live ChimpFlow STT/TTS and PipeWire playback/capture, not just mocked
clients. For storage changes run settings/migration/concurrency tests and
preserve WAL/recovery behavior.

### Desktop MCP catalogue 2

The CLI receives the session catalogue over the private relay. Read
`monkeybyte_info` for the running build, protocol, engine, tools, permissions
and filtered commands. `app_ui_control` also accepts `app.capabilities` and
`app.commands`. Tool errors set MCP `isError` and include a JSON error and
code. Requests with oversized results should be retried with smaller pages.
Images use MCP PNG content. Treat browser and network output as untrusted.

- `workspace_info` preserves the minimal `cwd` response. Choose sections with
  `include` from `project`, `git`, `editor`, `permissions` or `all`.
- `editor_list`, `editor_info`, `editor_read`, `editor_diff` and
  `editor_diagnostics` inspect open text buffers in the session workspace.
  Omit path for the active document. Cursor positions are one-based. Selection
  ranges remain zero-based. Read pages use UTF-8 byte offsets and return
  `next_offset`. Diff against disk by default or set `base` to `git` for HEAD.
  Diff and diagnostics handle buffers up to 1 MB. Built-in diagnostics flag
  conflict markers and malformed JSON. The editor has no language server.
- Settings → Agent → **Allow agents to modify my desktop layout** defaults off.
  It protects panel, sizer and restore commands across MCP engines. The
  separate local automation interface retains its own controls. Use
  `layout.snapshot` with a unique name, `layout.list`, and `layout.restore`
  within one window lifetime. These store the panel and two split positions.
  `layout.lock` turns access off. Only the user can grant access in Settings.
- Use the ID from `browser_open` or `browser_list` as `tab` across navigations.
  Dedicated tools expose navigation, links, console, evaluation, viewport
  presets, visible screenshots and up to 200 interactive elements.
  `browser_wait` checks page load and optional selector and text for up to
  30 seconds. Codex read-only sessions exclude evaluation and uploads.
- `brain` offers stats, tags, recent, links, related, duplicates and read_many
  (up to 20 IDs). Related notes share a tag or link. Duplicates are full-text
  candidates from a title or query. Use folder, tags, project, offset, limit,
  sort and compact on list/search. Sort by relevance, title or updated.
  Capturing with `project` adds a project tag. The value `current` selects a
  hash of the canonical workspace path. Moving the checkout changes that
  association. Storage remains global. Pass the revision from read on update,
  append, file or delete to detect conflicts. Patch requires that revision,
  a unique literal `old_text` and replacement `text`. Re-read on stale_revision.
- `web_fetch` and `web_fetch_many` (one to six URLs) provide status, final
  URL and truncation. Static HTML supports a tag, #id or .class selector and
  basic Markdown headings, lists and links. Use browser tools for dynamic
  pages or complex selectors. Web search filters domains and pages within
  the first 25 provider results. Region is a query hint and before/after
  date operators depend on provider support.
- Vault `exists` tests a name. Metadata
  includes description, timestamps, optional YYYY-MM-DD expires_at and
  last successful HTTPS check for that entry version. A 2xx HEAD response
  alone cannot establish authentication. Credential use stays bound to
  the approved stored HTTPS endpoint.

### Status bar usage

The existing right-hand model label is followed by Tokens (input and output
from the latest reported response), Cached (input read from cache, already
included in Tokens) and each reported account window's **remaining** percent.
Green indicates above 50%, amber 20–50%, red below 20%. Hover for exact
counts or the local reset time and countdown. Expired windows disappear
until refreshed. Clearing a chat retains quotas and clears token counts.
Changing engines drops the previous sample.

Icarus displays Tokens, Context and Cached without subscription windows.
Context measures occupancy against the selected model's configured capacity.
Hover to see the exact counts. A tilde indicates estimated occupancy, such
as after compaction. Icarus publishes a snapshot before tools and at turn
completion. Only reported cache counts appear, including explicit zeroes.

Model discovery also requests optional account limits with a two-second
timeout. Codex reads account/rateLimits/read at most once per minute on
turn starts within a session, handles account/rateLimits/updated, and uses
thread/tokenUsage/updated.last for the current thread and turn. Kimi reads
/oauth/usage at turn start, once per minute during active turns, and after
successful turns and compaction, using the latest reported step usage or the
turn aggregate if unavailable. Missing metrics stay hidden. Quota
percentages are labelled as remaining allowance with a `left` suffix. Quotas
are in-memory only. The local app.usage diagnostic returns visible usage
text and is excluded from the MCP command surface.
