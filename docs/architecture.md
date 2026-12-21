# Architecture

## Overview

A port of lx-music-desktop's desktop-lyrics window, split into seven independent projects with **zero shared C++ source**; the only contract between them is `docs/protocol.md` **v2** — a stdin/stdout player feed:

- **`lyrics-app/`** — a standalone Qt6 / C++23 desktop lyrics display with synchronized line rendering (the port of lx-music's `renderer-lyric` + `lyric-font-player`). It owns lyric acquisition, parsing, selection, and rendering.
- **`plugins/fooyin/`**, **`plugins/deadbeef/`**, **`plugins/rhythmbox/`**, **`plugins/audacious/`**, **`plugins/quodlibet/`**, **`plugins/vlc/`** — in-process adapters for their players. Each observes playback through the player's native API and supplies playing context to the app.

There is **one app for all players**, with one window, one global shortcut, one tray icon and one set of settings; it follows the player that started playing last. The app treats every player alike; an adapter contains no acquisition, parsing, or display code.

## Ownership and lifetime

The adapter lives **inside the player's process** (a Fooyin Qt plugin, a DeaDBeeF `DB_misc_t` module, a Rhythmbox libpeas plugin, an Audacious general plugin, a Quod Libet event plugin, a VLC interface module — never a separate process and never a service) and spawns `lx-lyrics-app --player-feed` as its **direct child** (never detached), with the child's stdin and stdout as the protocol pipes: stdin carries host→app JSON lines, stdout carries app→host JSON lines. Stderr carries only free-form logs and an adapter may leave it inherited from the player rather than piping it (Rhythmbox, DeaDBeeF, Audacious, Quod Libet and VLC do; Fooyin pipes the child's stderr and forwards it into the player's log — a piped stderr would have to be drained, since a full pipe blocks the app's logger).

That child is only a relay. It has no window and passes the lines on to the user's one running app over a private Unix socket, starting the app when there is none (`docs/protocol.md` §2).

Consequences:

- Several players can be open at once and still share one lyrics window. When the followed player quits, the window moves to another connected player or hides.
- The app outlives the player that started it, and stays in the tray until it is quit there. Players that are already open do not start it again; they reconnect if it comes back.
- An adapter needs no settings, shortcut or show/hide switch. All of those live in the app once instead of six times.
- The relay self-terminates within ~1 s if its parent process dies while the pipe stays open (a getppid() check); the startup sweep remains for leftovers from older builds.
- Nothing listens on a network port, and nothing depends on a session service such as MPRIS being there.

## Components

### lyrics-app

- Owns **acquisition**: for the file at `set_info.path`, the same-directory `<dir>/<completeBaseName>.lrc` sidecar (falling back to a Kugou `<dir>/<completeBaseName>.krc` — `krc1` header + 16-byte XOR + zlib inflate — when the `.lrc` is absent, empty or undecodable) and the embedded lyrics tag (TagLib) — joined when both exist — with encoding conversion (UTF-8 BOM / UTF-16 BOM / GB18030 / BIG5 via ICU). Every sidecar is capped at 10 MiB; a larger one is skipped with a warning.
- Owns **all parsing**: LRC, translation (`tlrc`), romaji (`rlrc`), word-level (`lxlrc`), and the `[awlrc:…]` container.
- Owns **all selection logic**: lxlrc-vs-lrc choice, extended-lyrics construction (translation/romaji swap), offset handling, and active-line recomputation from `played_time`.
- Owns **all rendering**: synchronized scrolling, active-line highlight (plain lines switch color as a whole; karaoke `lxlrc` lines fill word by word from the lyric clock, as lx-music's font-player does), colors/fonts/opacity, vertical and horizontal layouts, spectrum visualization, and window management (frameless, always-on-top, lock, hover-hide, etc.).
- Owns the full settings surface ported from `desktopLyric.*`, persisted in its own config store.
- Owns the one-app wiring: `FeedRelay` (what `--player-feed` runs), `PlayerHub` (every connected player, and which one the window follows), `GlobalHotkey` (runs the `lx-lyrics-hotkey` portal helper) and `TrayMenu`.
- Run modes: `--player-feed` (the relay an adapter spawns), no flag or `--background` (the app), `--demo` (self-fed fake track + synthetic spectrum).

### plugins/fooyin / plugins/deadbeef / plugins/rhythmbox

Each adapter:

- Provides the plugin shell for its player (Fooyin `Plugin`/`CorePlugin`/`GuiPlugin`, DeaDBeeF `DB_misc_t`, Rhythmbox `Peas.Activatable`) and nothing else a user would see. The one key it reads, the app's path, is written by `tools/install.sh`.
- Watches its player's playback API (Fooyin `PlayerController`, DeaDBeeF events + `streamer_get_playing_track_safe`, Rhythmbox `RBShellPlayer` signals) and pushes `set_info`/`set_status`/`set_play`/`set_pause`/`set_stop` lines carrying the file path, metadata, state, and position.
- Spawns the relay as its direct child when the player starts and strictly parses the two app→host actions (`get_analyser_data_array`, `close_requested`).
- Samples the player's analyser where one exists (Fooyin `VisualisationService`, DeaDBeeF `vis_spectrum_listen2`) and answers `spectrum` requests; Rhythmbox has no analyser API and declares `spectrum: false`.
- Contains **no** acquisition, lyric parsing, or display logic — it treats lyric strings as opaque and normally sends none at all.

### plugins/audacious

An Audacious **general plugin** (a `GeneralPlugin`, C++17 glue over a pure POSIX C transport) with no window, menu item or settings page; Audacious' Plugins page turns it on and off, and there is no per-user plugin directory. `spectrum: true` is real public API, not a guess: a general plugin subclasses the public `Visualizer` class and registers it with `aud_visualizer_add()`, so the host hands it 256 FFT frequencies on its 30 Hz vis timer — and registering it also switches the host's vis runner on for the whole session. Because `aud_drct_*` is documented as not thread-safe, every host call happens on the main thread: the hooks plus a 250 ms `TimerRate::Hz4` timer refresh a mutex-guarded snapshot that the feed's reader thread consumes.

### plugins/quodlibet

A single-module Quod Libet **event plugin** (`EventPlugin`). It spawns the child with `Gio.Subprocess` (stdin/stdout pipes, stdin made non-blocking) and runs entirely on Quod Libet's GTK main loop: the child's stdout is read with one armed async line read at a time, and the pending write queue is capped at `MAX_PENDING_LINES`. Quod Libet exposes no analyser to plugins, so the handshake declares `spectrum: false`; it does have a queryable fullscreen state, so `set_fullscreen` follows every main-window transition.

### plugins/vlc

A VLC **interface module** (`set_capability("interface", …)`) loaded as a background interface via `--extraintf=lxlyrics`. VLC 3.0 has no playback event a plugin can subscribe to from its own thread without holding an input object across callbacks, so the sampler is a 500 ms poll — `pl_CurrentInput()` → state/position/metadata → `vlc_object_release()` — and no VLC pointer survives a tick, so no VLC lock is held while the feed writes. The state/track/seek diffing lives in a VLC-free `mapper.c` that is unit-tested on its own; the handshake declares `spectrum: false` because no analyser API is reachable from a plugin.

## Decoupling boundary

The boundary is intentional and strict:

- **Adapter = playing context + transport.** It never reads lyric files, never converts encodings, never parses LRC, and never computes line numbers.
- **App = acquisition, parsing, selection, and rendering**, driven by its own settings.

Pushing selection logic (e.g. lxlrc-vs-lrc) or container decoding into an adapter would couple it to lx-music display semantics. All such decisions stay in the app.

## The protocol

`docs/protocol.md` defines the v2 contract: the `hello` handshake, the host→app action set (`set_info`, `set_lyric`, `set_status`, `set_offset`, `set_playbackRate`, `set_play`, `set_pause`, `set_stop`, `set_fullscreen`, `open_settings`, `spectrum`), the two app→host actions (`get_analyser_data_array`, `close_requested`), the JSON payload schemas, the 128-byte log-scaled spectrum format, the CLI contract (`--player-feed`, `--demo`), and the strict fail-fast error rules. Both sides parse strictly at the pipe boundary; a protocol error ends the session.

## Key decisions

- **Native C++/Qt6** for the app (no Electron) — the ported feature is rewritten as a Qt widget app.
- **One app, thin adapters** — the adapters connect to a single app over its own pipe and socket. MPRIS could have replaced them, but not every system has it and it is not dependable everywhere, and the project does not rely on something external for a connection between its own two halves unless it has to. The app reads the lyrics itself, so every adapter stays thin and the acquisition logic exists exactly once.
- **Full settings port** — the `desktopLyric.*` key set is carried over verbatim, but the default values are tuned to user preference (enable, isAlwaysOnTop, isAlwaysOnTopLoop, fullscreenHide, width, fontSize, opacity, isZoomActiveLrc deviate from upstream); window positions default to auto (null).
- **User-tuned behavior deviations** — the close button fades the content out (300 ms, reusing the reference's `#container` opacity-transition idiom) before hiding it, where the reference closes the window instantly; and the active lyric line renders at the full configured played color, where the reference's hardcoded `body { opacity: .8 }` dims every pixel to 80%. Non-active lines keep that dimming here (applied per-line as `(opacity/100) × lerp(0.8, 1.0, colorProgress)` instead of a window-wide effect); every other way of hiding it is instant like the reference.
- **Lyric sources: tags + local `.lrc` (Kugou `.krc` fallback)** — embedded-tag lyrics and sidecar files only; online lyric APIs are deferred.
- **Spectrum is optional per host** — the analyser stream is part of the protocol, the float→byte conversion is defined in `docs/protocol.md`, and a host without an analyser declares `spectrum: false` (the app then never asks).
- **Separate app process + pipes** instead of an embedded window — keeps the display host-agnostic and testable, at the cost of a small process per player.

## Status

An active port of lx-music-desktop's desktop-lyrics window (Apache-2.0), with attribution. The ported app logic keeps Apache-2.0; the adapters are GPL-3.0-only, which their hosts permit (Fooyin is GPL-3.0; Rhythmbox, Quod Libet and VLC are GPL-2.0-or-later, whose "or later" clause allows a GPL-3.0 plugin; DeaDBeeF's plugin API header is zlib-licensed; Audacious' libaudcore is BSD-2-Clause). Research reports live in `docs/research/`.
