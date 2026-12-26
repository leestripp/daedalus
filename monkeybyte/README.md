![MonkeyByte banner](resources/banner.png)

# MonkeyByte

A native desktop **AI code editor** written in C++23 with GTK4 / gtkmm —
a GTK4 port of a previously browser-based UI. The full behavioral
specification lives in [`docs/design.md`](docs/design.md).

Pick a workspace folder, edit files in a GtkSourceView editor, and talk to
an agent in the chat panel. The engine selector starts the matching
`icarus app-server`, `codex app-server` or `kimi web --json` child automatically. Install the
matching Icarus binary beside MonkeyByte or on PATH for native providers
including Strata. Codex is optional and uses its own CLI login, model list,
reasoning levels and sandbox. New profiles default to Workspace write. Saved access settings take precedence. **Full access** disables the Codex sandbox across workspaces.
Use it only for trusted projects. Commands inherit the desktop user's file,
network and display access and can use sudo if the operating system permits it.
With **Never ask**, commands can run without approval outside the workspace.
While idle, choose **Ask when needed** (default) or **Never ask**
for Codex command approvals. **Never ask** runs permitted commands and blocks
actions requiring extra permission. This preference applies across workspaces
from the next message. Switch engines while idle. Clearing a Codex chat starts a new
conversation on the next send and leaves the old thread in Codex.

Agent Chat shows inline images, first-page PDF previews, video previews and
audio controls. On SVG cards, choose **Open SVG in MonkeyByte browser**
to play self-contained declarative animations. Scripts stay disabled.
Install Ubuntu packages `librsvg2-bin` for static SVG previews
and `poppler-utils` for PDF thumbnails, titles and page counts. Install
the Ubuntu `ffmpeg` package for video posters and durations before playback
(`/usr/bin/ffmpeg` and `/usr/bin/ffprobe`). Video uses the GTK media
backend and its installed codecs. Install Ubuntu's `mpv` package for inline
audio. Without `/usr/bin/mpv`, use **Open in default app** on the audio card. See [Agent Chat media](docs/design.md#agent-chat-media).

**Open in default app** uses the MIME associations where MonkeyByte runs.
In a Wayland-only container, install a Wayland image viewer such as Ubuntu's
`eog` and check `gio mime image/png`. If it lists ImageMagick Display as the
default, use `gio mime image/png org.gnome.eog.desktop` and repeat for
`image/jpeg`, `image/gif` and `image/webp` as needed. Display requires X11.

### CLI agents and desktop access

MonkeyByte is a frontend for CLI tools. **Only Icarus links Daedalus.**
Select an idle agent in the chat header or Settings → CLI Agents.

| Agent | Setup |
|---|---|
| Icarus | Configure Strata, LM Studio or Ollama, fetch models and choose one in Icarus Models. |
| Codex | Install `codex` and run `codex login`. |
| Kimi Code | Install `kimi` and run `kimi login`. Kimi supplies model and thinking options. |
| OpenCode | Install with npm from CLI Agents or put `opencode` on PATH. Choose a provider/model from the picker. |

**OpenCode is experimental.** Use trusted workspaces. Its native server
can run commands without asking MonkeyByte. Send queues work and Steer
guides the next model call. Free models have usage limits. In OpenCode
1.19.6 the native runner did not expose the desktop MCP tools to the model.
Goals, compaction, skills listing, review and forking are unavailable in this driver.

The desktop supplies the workspace, browser and document actions, live
selection, undoable selection replacement, Second Brain, web search and
a vault broker. Settings → Agent controls individual tools. Icarus, Codex and Kimi Code
receive them through the session-only `monkeybyte` MCP server. Agents can create or replace entries
with `store`, merge changes with `edit`, retrieve secrets with `get` and
remove entries with `delete`. Icarus Auto-approve and Kimi or Codex Never ask
allow vault operations without prompting. Codex read-only blocks mutations.
Only fields are encrypted in the shared vault. Names and descriptions are
plaintext. Tool inputs and retrieved secrets may reach the model provider
and remain in session history. A CLI with unrestricted user-level filesystem access can
still access local data independently. Choose permissions accordingly.

## Requirements

- CMake ≥ 3.28, Ninja or Make, a C++23 compiler
- gtkmm-4.0, gtksourceview-5, webkitgtk-6.0, vte-2.91-gtk4, md4c,
  libcurl, libxml2, sqlite3, nlohmann_json ≥ 3.11, libpipewire-0.3
- Network access on first configure (fetches OmniNet)

## Build & run (development)

```bash
# Run from the monorepo root
cmake -S . -B build
cmake --build build
./monkeybyte/run.sh
```

The launcher rebuilds MonkeyByte and sets the local GSettings schema path.
To start the superbuild executable directly from the repository root, use

```bash
GSETTINGS_SCHEMA_DIR="$PWD/build/gschemas" ./build/monkeybyte/monkeybyte
```

## Install (no sudo required)

```bash
./install.sh            # installs to ~/.local
./install.sh /some/dir  # or a custom prefix you can write to
```

The root installer builds and installs all enabled components. For MonkeyByte it installs the binary to `bin/`, themes to `share/monkeybyte/data/`,
the compiled GSettings schema to `share/glib-2.0/schemas/`, a
freedesktop entry to `share/applications/monkeybyte.desktop`, and the
monkey-head icon (`resources/monkeybyte.svg`) to
`share/icons/hicolor/scalable/apps/` — so the app
shows up in your desktop's launcher. Under the
default `~/.local` prefix, GSettings finds the schema automatically via
XDG data dirs, so the installed binary runs from anywhere:

```bash
~/.local/bin/monkeybyte
```

(Make sure `~/.local/bin` is in your `PATH` if you want to just type
`monkeybyte`.)

To print the shared Git-tag release version and exit without starting GTK:

```bash
monkeybyte --version   # or: monkeybyte -V
```

The main window title also shows the version before the current workspace
name.

## Optional local voice (ChimpFlow)

MonkeyByte can use a local `ChimpFlow` gateway for assistant
read-aloud and microphone dictation. Audio and transcripts stay on the
machine; MonkeyByte accepts only loopback HTTP URLs (`localhost`,
`127.0.0.1`, or `[::1]`).

1. Start ChimpFlow (default `127.0.0.1:8090`) and create a dedicated key
   with **both `tts` and `stt` scopes**. Set it as `CHIMPFLOW_KEY`, or enter
   it in Settings; an empty key field uses the environment variable.
2. Open **Settings → ChimpFlow**. Keep the server at `http://127.0.0.1`
   and port `8090`, then click **Refresh Models / Voices**.
3. Select the discovered TTS model, STT model, and voice. Selecting a voice
   plays a short preview; **Preview Voice** replays it.
4. Enable local voice support, read-aloud, and/or dictation as desired,
   then click **Save & Reload ChimpFlow** below the voice settings. The master
   switch is off by default.

A dot beside **ChimpFlow** marks unsaved changes. You can switch settings
pages and return to your edits. Reverting all edits or saving clears the dot.
Saving reloads MonkeyByte’s voice configuration and leaves the gateway running.

ChimpFlow normalizes the generated speech. MonkeyByte plays those samples
without another loudness pass; the speech-volume control applies only the
selected playback gain (100% is unity gain, with no extra amplification or
attenuation).

The chat microphone records on the first click and transcribes on the
second. The transcript is inserted at the input cursor for review and is
**never sent automatically**. With read-aloud enabled, complete assistant
sentences are queued for speech as they stream in; the final partial sentence
is spoken when the bubble closes. `tell_user` messages are included. Speech
stays FIFO, and restored history, user messages, tool cards, and status
notices are not spoken.

Starting a recording, pressing **Stop**, or switching workspaces clears
queued speech and silences the interrupted reply. A new turn or a submitted
**Steer** resumes narration. Recording alone leaves the old reply silent.
The speaker control sets the volume for narration and voice previews.

If dictation works but narration is silent, check **read-aloud**, the speaker
volume and **Preview Voice** separately. A working microphone only confirms
the input path. If PipeWire misses playback completion, MonkeyByte reports
a timeout five seconds beyond the clip duration and tries the next sentence.
Check `$XDG_DATA_HOME/monkeybyte/monkeybyte.log` (normally
`~/.local/share/monkeybyte/monkeybyte.log`) for synthesis, decoding or
playback failures. See [Voice and audio](docs/design.md#7-voice-and-audio).

## Multiple instances

MonkeyByte is a non-unique GApplication: you can run as many instances as
you like side by side, one per workspace. Pass a folder to open that
workspace in the new instance (a file path opens its parent folder):

```bash
monkeybyte ~/src/project-a &
monkeybyte ~/src/project-b &
```

With no folder argument each instance restores the most recently used
workspace. Global settings (theme, providers/models, interface options)
are shared between instances — the settings DBs use WAL + busy timeouts
and GSettings/dconf is multi-process safe — but window state is per
instance. Only the first instance owns the HTTP control port; later
instances log a warning and run without it (override with
`MONKEYBYTE_CONTROL_PORT`). Running two instances on the *same* workspace
is not supported (they would share its `.daedalus/` agent state).

## CLI installation and updates

Open **Settings → CLI Agents** and choose **Install** beside Codex, Kimi
Code or OpenCode. OpenCode requires Node.js and npm. After installation, sign in using the command
shown there and choose **Select**. Icarus is bundled and stays installed.

The standalone installers support Linux x86-64 and ARM64 and use curl,
GNU tar, sha256sum and timeout. Downloads go to a private staging directory
under `~/.local/bin`. MonkeyByte checks the publisher's checksum and the CLI
version before installing. **Uninstall** shows the exact target for confirmation
and keeps your settings and chat history. Use the original package manager
for system-wide installations.

MonkeyByte checks for updates at startup. Choose **Update**, **Update all**
or **Later** in the popup. To bypass the daily release cache or turn off
automatic checks, use **Settings → CLI Agents**.

## Chat agent

Dictate or type a message. Enter sends and Shift+Enter inserts a newline.
Type `/` to see commands for the active CLI. Use `/help`, `/status`, `/model`,
`/skills`, `/compact` or `/fork` with any engine. Icarus and Codex also support
`/review`. Send recognizes complete commands and passes paths and unknown
slash-prefixed text through as ordinary input.
Steer guides an active Icarus, Codex or Kimi Code turn. Send queues a follow-up.
Kimi applies corrections at the next safe point and may start a continuation.
Its local server starts without opening a browser. Use Kimi Code 2.10.1
or a compatible version with KAP 1.x.

Each CLI manages its own history, permissions and tools.

Click **Goals** or enter `/goals` to see the current objective, usage, queue
and history. Use **Start goal** for a new objective and **Queue next** for
follow-ups that should run after successful completion. You can reuse a name
such as MVP. Pause or interrupt before editing an active goal. Clear archives
the current objective. **Start next** runs the first waiting item manually.
The [goal controls](docs/design.md#conversation-goals) vary by engine.
Kimi goal controls require libcurl with WebSocket support.

- **Keep typing while it works** — the input is never disabled. Messages
  sent mid-turn with **Send** are queued (FIFO) and run when the current
  turn finishes. To steer an active task, type the guidance and click
  **Steer** (above Send). It lights up immediately on Send and stays active
  through startup, thinking, tool calls and validation. Icarus applies guidance
  after the current tool-call batch, before the next model request.
  If the turn ends first, the text stays in the composer so it can be sent
  normally. Stop interrupts the current turn and clears queued work;
  cancelled turns never leak stale messages into the next one.
- **Session continuity** — the conversation persists across restarts
  (per workspace). On startup MonkeyByte restores the history supplied
  by the selected CLI. Compaction can summarize older messages. The
  transcript is virtualized for long sessions; scrolling up pauses automatic
  following, and **Jump to latest** returns to the newest activity.
- **Live feedback** — streamed replies, per-tool progress cards with live
  command output, context/token stats in the status bar, and error
  banners with actionable hints (bad API key, rate limit, …) while
  transient failures retry in the background.
- **Approvals** — choose in the agent panel before sending a message.
  Icarus offers Ask for approval and Auto-approve. Kimi Code offers Always ask,
  Ask when needed and Never ask. Codex has separate access
  and approval controls. Each CLI remembers its own selection.
- **Skills and tools** — Settings → Agent controls Icarus skills, core tools
  and additional MCP servers. Each CLI discovers its own skills.

### One skill for all three CLIs

Put a shared skill at `~/.agents/skills/<name>/SKILL.md` with YAML `name`
and `description` fields. Start a fresh session. Refer to the `monkeybyte`
server and its advertised names. Some clients prefix them with
`mcp__monkeybyte__` or require a tool search. Skills provide instructions.
The server provides access and enforces the current window’s permissions.

Call `workspace_info` to check the root. Use `editor_open` with a path and
optional one-based line, then `editor_selection`. Pass the returned path,
revision and range unchanged to `editor_replace_selection` with new `text`
for an unsaved edit. Refresh the selection after a conflict. Use
`browser_open` and `browser_read` for visible pages, `web_search` and
`web_fetch` for research, `brain` for Second Brain, `vault` for brokered
operations and `app_ui_control` for allowed UI commands. Respect missing
tools and approval denials. The HTTP automation port is separate.

## Project types

Workspaces can have a **project type** that focuses the agent: a tailored
system prompt, starter-file templates, and detection rules. Built-in types:
Generic, C++ (C++23), Web (HTML/JS), Filmmaking.

- **Creating a workspace**: Workspace panel '+' menu → "New Workspace…"
  creates the folder, applies the chosen type, scaffolds the type's
  starter files plus a stamped AGENTS.md, and opens it. (Open Workspace
  stays a pure folder picker — it never creates or types anything.)
- **Choosing a type for an existing folder**: Workspace panel '+' menu →
  "Set Workspace Type…". Type is auto-detected from the folder's files
  (e.g. `CMakeLists.txt` → C++, `*.fountain` → Filmmaking); setting it
  writes a `<!-- monkeybyte:type: <id> -->` stamp into AGENTS.md so the
  choice sticks across sessions and tools.
- **Managing types**: Settings → Workspace lists the library with
  Edit Prompt… (rewrites the type's .md body, front matter preserved),
  Rescan, Open Types Folder and New Type. Types are plain Markdown files
  with front matter in `~/.local/share/monkeybyte/project-types/`
  (`<id>.md` + optional `<id>.templates/` starter files), editable and
  shareable like any file. The same tab also holds the advanced per-model
  prompt overrides, which always win over the workspace type prompt.
- **Filmmaking**: screenplays are written in Fountain (`.fountain`), the
  open plain-text screenplay format; everything else (treatments, shot
  lists, notes) is Markdown. Right-click a `.fountain` file for "Open as
  Screenplay Preview" and "Export to PDF…" — both need an external
  converter on PATH: `wrap` (preferred) or `screenplain`. The preview has
  a zoom bar (− / percentage / +, or Ctrl+- / Ctrl++ / Ctrl+0); since
  screenplay HTML is styled for print, the default zoom is display-aware
  (monitor DPI and scale factor plus the desktop text-scaling setting), so
  text stays readable on high-DPI screens. The zoom you pick is shared by
  all screenplay previews for the session.

## Opening files

Clicking a file in the Workspace tree opens it in the editor when it's a
text-like format (anything GIO classifies as `text/plain` or a subtype —
code, Markdown, JSON, shell scripts, … — with a content sniff as fallback).
Media and other binary formats (`.mp4`, `.mp3`, `.mov`, images, PDFs,
archives, …) are instead handed to the **system-default application** via
the freedesktop file associations (the in-process equivalent of
`xdg-open`) — no internal viewer, no giant binary dumped into an editor
tab. The tree's right-click menu also has **"Open with System
Application"** on every file, handy for opening e.g. a `.md` in a real
Markdown editor or an `.svg` in Inkscape. If a file type has no
application registered, MonkeyByte tells you instead of failing silently.

## Built-in browser

MonkeyByte has a real web browser built into the editor area (WebKitGTK —
JavaScript enabled, arbitrary local/remote URLs). Open one from the ☰
tab-bar menu (**Open Browser**, loads the home URL from Settings →
Interface) or let Icarus open one for you — typically the dev server it
just started.

Features:

- **Navigation bar** — back/forward/reload plus an editable address entry
  (bare hosts like `localhost:3000` are normalized automatically).
- **📱 device presets** — screen-size menu with Phone / Tablet / Laptop /
  Desktop presets (iPhone, Galaxy, Pixel, iPad, 1366–2560 px) plus
  **Rotate** and **Fit to Window**. A preset constrains the *real* WebKit
  viewport, so width-based media queries respond exactly as on the device;
  phone presets also spoof a mobile User-Agent for UA-sniffing sites.
  Presets smaller than the tab sit centered; ones larger than the window
  (e.g. a 1920×1080 desktop on a small screen) get scrollbars to pan
  across the full viewport.
- **Preview tabs** — workspace markdown and HTML files open as rendered
  previews alongside code tabs ("Open as …" in the Workspace tree).
  Markdown previews have a **Refresh** button in the file header that
  reloads the document and its relative images from disk.
- **Agent integration** — CLI agents can drive and inspect browser
  tabs (`browser.open / navigate / read / eval / links / console /
  upload / device`), e.g. open your app, read the rendered page, click
  around and report console errors. `browser.device {}` lists the stable
  preset IDs and current viewport; `{preset:"iphone-14-15"}` selects a
  device, `{rotate:true}` rotates it, and `{fit:true}` fills the tab. This
  drives the same real WebKit viewport and User-Agent path as the 📱 menu,
  so the agent can verify responsive breakpoints with `browser.eval`.
  Also available over the HTTP control port for external automation.

Browser tabs keep no history across restarts and can't be saved/deleted —
closing the tab closes the session.

## Embedded terminals

Choose **Open Terminal** in the document tab bar's ☰ menu to open a real
shell in the workspace root. Every invocation creates an independent,
numbered **Terminal N** tab, so commands, working directories, output, and
scrollback do not leak between tabs. MonkeyByte starts `$SHELL` when it is
set; otherwise it uses the account's login shell, with `/bin/sh` only as the
last fallback. This preserves normal shell behavior such as Bash's path-aware
prompt and Tab completion (provided by Bash and `bash-completion`).

Terminal tabs fill the document body and use the same switching,
close, close-others, and close-all actions as file tabs. Closing a tab
closes its PTY and hangs up its shell. Terminals are ephemeral workspace
tools rather than files: they are not restored across restarts and have
no save, delete, reveal, or dirty-state behavior.

## Tests

```bash
ctest --test-dir build --output-on-failure  # all tests from monorepo root
./build/monkeybyte/unit_tests              # only monkeybyte's own suite
```

## Project layout

- `src/monkeybyte/` — application code (see the MonkeyByte section of `../AGENTS.md`)
- `tests/` — assert-based unit tests (no framework)
- `data/` — GSettings schema + dark/light CSS themes
- `docs/design.md` — full design specification (authoritative)
- `../AGENTS.md` — consolidated contributor/agent guidance (MonkeyByte section)

## License

[MIT](../LICENSE)
