# LX Lyrics — standalone display app

## What it is

A standalone desktop lyrics display for Linux, written in Qt6 / C++23 — a port of the
desktop-lyrics window from [lx-music-desktop](https://github.com/lyswhut/lx-music-desktop)
(`renderer-lyric` / `lyric-font-player`) into a self-contained widget application.

The app is **host-agnostic**: it knows nothing about Fooyin or any specific player. A player-side
adapter drives it over the stdin/stdout player feed documented in `../docs/protocol.md` (v2); the
app owns **all** lyric acquisition, parsing, line selection, and rendering.

## Features

- **Synchronized lyrics** with active-line highlight. Plain lines switch to the played color as
  a whole; karaoke (`lxlrc`, `<start,duration>` word tags) lines fill word by word from the
  lyric clock like lx-music, keep their played color once passed, and follow
  `isFontWeightFont` for bold.
- **Sidecar acquisition**: `<dir>/<completeBaseName>.lrc` first, then a Kugou
  `<dir>/<completeBaseName>.krc` when the `.lrc` is absent, empty or undecodable (`krc1` header,
  zlib stream XORed with the reference 16-byte key, timestamps rewritten to `[mm:ss.mmm]` so
  millisecond starts are preserved). A usable `.lrc` always wins; every sidecar is capped at
  10 MiB, and embedded tags (TagLib) are joined after the sidecar when both exist.
- **Decimal LRC fractions**: `[00:01.5]`, `[00:01.50]` and `[00:01.500]` all mean 1500 ms, and
  `[00:01.005]` means 1005 ms — a deliberate deviation from line-player.js, which reads the
  fractional digits as whole milliseconds.
- **Fully transparent when locked**: locking the window fades the background to fully
  transparent (no shading) over 400 ms; unlocking restores the normal shade.
- **Smooth active-line color transition**: the active line cross-fades between the unplayed
  and played colors over 600 ms — the outgoing line decays while the incoming line fades in.
- **Long lyric lines wrap** when `ellipsis` is off; with `ellipsis` on they stay a single
  truncated line with a trailing "…".
- **Always-centered active line**: the active line stays centered even for the first and
  last lines.
- **Active-line zoom capped at 1.2×**: the zoom eases in and out over 600 ms — the outgoing
  line shrinks back while the new active line grows.
- **Horizontal and vertical** layouts (`desktopLyric.direction`).
- **Full port of lx-music's desktop-lyric settings**: played/unplayed/shadow colors, font family,
  font size (10–80), window opacity (6–100%), line gap (0–25 px), text align, scroll align,
  ellipsis on overflow, active-line zoom, font-weight toggles, window flags (lock, always-on-top,
  show in taskbar, hover-hide, fullscreen-hide), and a reset-to-defaults action.
- **Control bar**: close, lock, font size ±, opacity ±, zoom, always-on-top, and a settings gear.
- **i18n**: zh-cn, zh-tw, en-us.
- **Spectrum visualizer**: a full-window backdrop of 128 faint white bars behind the lyric
  lines (the reference `common-audio-visualizer` placement), host-fed over the feed at 25 fps.
  It pulls frames only while playback is running, the setting is on, the window is visible, and
  the host declared `spectrum: true`.
- **Pause-hide**: the window hides while playback is paused.
- **One app for every player**: it follows the player that started playing last, with one tray icon and one global shortcut (`Ctrl+Alt+L` unless the desktop assigned another).
- Drag to move, resize, lock, always-on-top.

## Build

Prerequisites:

- Qt 6 >= 6.4 — Widgets, Network (its local sockets), Svg at run time for the icon
- gio-2.0 (optional) — the `lx-lyrics-hotkey` helper behind the global shortcut
- TagLib (2.x) — embedded lyric tags
- ICU (`libicuuc`) — GB18030 / BIG5 decoding
- zlib — inflating Kugou `.krc` sidecars
- CMake >= 3.21 (as declared in `CMakeLists.txt`), Ninja
- A C++23 compiler

```sh
cd lyrics-app
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
```

Or use the project's `tools/install.sh` to build and install the app — together with every adapter
whose player is installed on the machine, or with the ones named via `--player NAME` (`--player all`
installs all six).

## Run modes

```sh
./build/lx-lyrics-app --demo             # self-fed demo
./build/lx-lyrics-app                    # the app; opens its settings
./build/lx-lyrics-app --background       # the app, without opening anything
./build/lx-lyrics-app --player-feed      # the relay a player's adapter spawns
```

- **The app** lives in the tray. It listens for players on `$XDG_RUNTIME_DIR/lx-lyrics.sock`, shows
  the lyrics window while one is connected, and stays until it is quit from the tray menu. Starting
  it again only opens the running one's settings. When a player started it, its log is
  `~/.cache/lx-lyrics/app.log`.
- `--player-feed` — no window. Speaks protocol v2 over stdin/stdout with the adapter that spawned
  it and carries the lines to the app, starting the app when there is none (`../docs/protocol.md`
  §2). **EOF on stdin means the player is gone** and ends it. The app reads the lyrics for
  `set_info.path` itself.
- `--demo` — no host. The app self-feeds a fake track through the **same** pipeline as a host
  `set_info` message, so the full parse/render path is exercised. That snapshot carries the
  playback state (`isPlay` + `played_time`), so playback starts from the snapshot with no extra
  `play(0)`. The visualizer is self-fed too (a synthetic transport answers the same pull
  requests a host answers), so `--demo` with `desktopLyric.audioVisualization` on renders
  animated bars with no host attached.
`LX_LYRICS_SOCKET` moves the socket, for tests or a second, separate instance.

The app forces the xcb platform and `QT_FORCE_STDERR_LOGGING=1` at startup — Qt ≥ 6.11 silences
`qInfo`/`qWarning` when stderr is a pipe, which is exactly the feed setup. Set either environment
variable beforehand to override.

## Config

Settings persist to `~/.config/lx-lyrics/config.json` (per `QStandardPaths::ConfigLocation`).
There are 37 keys total — 31 `desktopLyric.*` keys plus 6 display-affecting `common.*` /
`player.*` keys. Condensed defaults:

| Group | Keys (default) |
|---|---|
| Window | `enable`(true) `isLock`(false) `isAlwaysOnTop`(true) `isAlwaysOnTopLoop`(true) `isShowTaskbar`(false) `pauseHide`(true) `audioVisualization`(false) `fullscreenHide`(false) `isDelayScroll`(true) `isLockScreen`(platform) `isHoverHide`(false) `isShowNoLyricMetadata`(true) `width`(300) `height`(300) `x`/`y`(null = auto-position) |
| Layout | `direction`(horizontal) `scrollAlign`(center) |
| Style | `align`(center) `font`("") `fontSize`(14) `lineGap`(15) `lyricUnplayColor`(rgba(255,255,255,1)) `lyricPlayedColor`(rgba(7,197,86,1)) `lyricShadowColor`(rgba(0,0,0,0.18)) `opacity`(100) `ellipsis`(false) `isZoomActiveLrc`(true) `isFontWeightFont`(true) `isFontWeightLine`(true) `isFontWeightExtended`(true) |
| Player | `common.langId`(null) `player.isShowLyricTranslation`(false) `player.isShowLyricRoma`(false) `player.isSwapLyricTranslationAndRoma`(false) `player.isPlayLxlrc`(platform) `player.playbackRate`(1.0) |

Writes are debounced (500 ms) so rapid settings changes do not thrash the disk.

Loading and setting are **type-strict**: a JSON value whose type does not match the key falls back
to that key's default on load, and `set()` rejects it (no signal, no store change). The string
`"false"` is not a boolean and `"middle"` is not an int; integral JSON numbers still coerce to Int
(`300.0` → `300`, in range), while the null-default keys (`x`/`y`, `common.langId`) preserve the
value's natural type so null round-trips.

## Settings dialog

Press **`Ctrl+,`** to open the settings dialog (the control bar hides when the window is locked,
so the shortcut is the way back). Every change writes through the config and re-renders live.
The tray icon's menu and the application menu entry open it too.

## Out-of-sync lyrics

Press **`Ctrl+Up`** to show the lyrics 0.5 s earlier, **`Ctrl+Down`** to show them 0.5 s later,
and **`Ctrl+0`** to reset; a short toast shows the current adjustment. The adjustment adds to any
offset the player sends, applies to the current track only (the next track starts from 0) and is
not saved.

## Tests

Nine suites, run with CTest:

```sh
QT_QPA_PLATFORM=offscreen ctest --test-dir build
```

The `config` suite constructs a `QApplication`; without `QT_QPA_PLATFORM=offscreen` it aborts on a
headless box with no display server.

| Suite | Binary |
|---|---|
| engine | `lyrics-app-tests` |
| lyricplayer | `lyrics-app-lyricplayer-tests` |
| feed | `lyrics-app-feed-tests` |
| hub | `lyrics-app-hub-tests` |
| config | `lyrics-app-config-tests` |
| renderer | `lyrics-app-renderer-tests` |
| controller | `lyrics-app-controller-tests` |
| orphan | `lyrics-app-orphan-tests` |
| hotkey_helper | `lyrics-app-hotkey-tests` |

The `hub` suite covers the one-app wiring over real sockets: which player is followed, what the
relay replays, and when it starts, waits for or gives up on the app.

The `feed` suite compiles **both halves** of the wire contract — the app's `FeedReader` and the
Fooyin adapter's Fooyin-free `FeedWriter` (`../plugins/fooyin/src/feedwriter.cpp`) — and asserts
the strict v2 parse rules (including the integer-ms rule for `played_time`/`time`/`tempOffset`),
`set_info` lyric precedence, the encoding fixtures, the Kugou `.krc` sidecar decode (plus `.lrc`
precedence, corrupt/truncated input and the 10 MiB cap), the 128-byte spectrum rule,
`close_requested`, the stdin-EOF path, line reassembly across `readyRead` bursts (LF and CRLF),
the 1 MiB cap on a line that never terminates, and that a sink which stops accepting lines
(closed stdout pipe) degrades to dropped app→host lines instead of killing the app.

**Test fixtures**: `tests/fixtures/sample.lrc` (UTF-8) and `tests/fixtures/sample-gbk.lrc` (the
same lyrics encoded as GBK bytes) are rerunnable e2e fixtures for the encoding path:
`iconv -f GBK -t UTF-8 tests/fixtures/sample-gbk.lrc` must equal `tests/fixtures/sample.lrc`
(the `feed` suite asserts exactly this). `tests/fixtures/embedded-lyrics.flac` carries
`LYRICS=[00:00.00]Embedded line one\n[00:01.00]Embedded line two` for the embedded-tag path.
`tests/fixtures/sample.krc` is a `krc1` header followed by a zlib stream XORed with the reference
16-byte Kugou key; the `feed` suite asserts both the decoded text (with millisecond starts padded
to `[mm:ss.mmm]`) and the `.lrc`-wins precedence, corruption/truncation handling and the 10 MiB
cap.

## Wayland note

Always-on-top, click-through, and window transparency are X11-native best effort. Under a Wayland
compositor Qt has no standard way to raise the window above others — use KDE window rules
(System Settings → Window Management → Window Rules) to force e.g. **Keep Above** for the app.
The app forces the X11 (xcb) platform at startup so client-side `move()` is honored and the saved
window position/size restores reliably on restart (Wayland compositors ignore client-set
positions). Set `QT_QPA_PLATFORM` beforehand to override the forced platform. Always-on-top
remains compositor best-effort on Wayland — rely on the KDE window rules there.

## License

Apache-2.0. Lyric parsing/rendering logic is ported from lx-music-desktop (Apache-2.0) — see the
SPDX header at the top of each source file.
