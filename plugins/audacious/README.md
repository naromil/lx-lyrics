# lx-lyrics Audacious adapter

A thin [Audacious](https://audacious-media-player.org/) general plugin (`lxlyrics.so`) that connects
the player to the **LX Lyrics** app over the **protocol v2 stdin/stdout player feed**
(`../../docs/protocol.md`). It has no settings page, menu item or shortcut of its own, and it never
reads lyrics: the app owns all of that.

## Requirements

- **Audacious ≥ 4.6.1**, with its headers. Upstream pins this hard:
  - The plugin header carries the API version it was compiled against
    (`const int version = _AUD_PLUGIN_VERSION;`, `src/libaudcore/plugin.h:127`) and 4.6.1 sets both
    bounds to 49 (`_AUD_PLUGIN_VERSION_MIN`/`_AUD_PLUGIN_VERSION`, `plugin.h:50-51`), where 4.6 had
    48 (tag `audacious-4.6`, same two lines). The loader rejects anything outside that window
    (`plugin-load.cc:85-91`, *"… is not compatible with this version of Audacious"*), so **one
    binary cannot serve both 4.6 and 4.6.1** — this adapter is built against 4.6.1 (the current
    release) and therefore declares **4.6.1** as its floor.
  - The headers install as `libaudcore/*.h` under the prefix
    (`install_headers(libaudcore_headers, subdir: 'libaudcore')`, `src/libaudcore/meson.build:141`),
    and `pkg-config audacious` names the prefix (`audacious_include_dir`, its `audacious.pc`).
- **libaudcore**: the module links `-laudcore`, exactly like upstream's plugins do through their
  `audacious_dep` (`audacious-plugins/src/songchange/meson.build`). Nothing else: **no libaudgui,
  no libaudqt, no GTK/Qt** — the plugin has no window, menu item or preferences page.
- **C++17** for the glue and **C11** for the transport: libaudcore's plugin API is a C++ class
  hierarchy (`plugin.h:119` `class LIBAUDCORE_PUBLIC Plugin`, `:498`
  `class LIBAUDCORE_PUBLIC GeneralPlugin`), and upstream builds with `cpp_std=gnu++17`
  (`meson.build:6`).
- `lx-lyrics-app` installed (e.g. by `../../tools/install.sh`), findable on `$PATH`.

## Build

CMake (headers via pkg-config, or an explicit include dir):

```sh
cmake -B build -G Ninja                                        # pkg-config audacious
cmake -B build -G Ninja -DAUDACIOUS_INCLUDE_DIR=/path/to/include
cmake --build build          # -> build/lxlyrics.so
ctest --test-dir build       # hermetic feed tests
```

A bare `cmake` configures **Debug** (the same default the app project uses); pass
`-DCMAKE_BUILD_TYPE=Release` for the plugin you install. The configure step **requires** the
Audacious headers — a bare `cmake -B build -G Ninja` FATAL_ERRORs when they are missing — while the
`feed_test` target builds only `feed.c` + `json.c`, so `ctest` runs with no Audacious installed.

Or directly, with the same four sources:

```sh
INC=$(pkg-config --variable=audacious_include_dir audacious)   # or a checkout's src/
cc  -std=c11  -fPIC -O2 -I"$INC" -Isrc -c src/feed.c src/json.c
c++ -std=gnu++17 -fPIC -O2 -I"$INC" -Isrc -c src/plugin.cc src/spectrum.cc
c++ -shared -o lxlyrics.so feed.o json.o plugin.o spectrum.o $(pkg-config --libs audacious) -lpthread -lm
```

The module name matters: the loader looks up `aud_plugin_instance` inside every scanned file
(`plugin-load.cc:75`) and takes the file **basename** as the plugin id
(`plugin-registry.cc:109-118`), while only files ending in `PLUGIN_SUFFIX` are scanned at all
(`plugin-load.cc:134`; `.so` on Linux, `meson.build:121`). Upstream builds its plugins the same way,
with `name_prefix: ''`.

## Install

Audacious scans **`<PluginDir>/General/`** for `*.so` (`plugin-load.cc:35-37` lists the category
subdirectories, `:155-164` scans them), where `PluginDir` is the compiled-in `INSTALL_PLUGINDIR` =
`<prefix>/lib/audacious` (`meson.build:159`, `:172`; `runtime.cc:188`), **relocated to match the
running executable** (`runtime.cc:198-243`) so a locally built Audacious finds its own tree.

```sh
# a distro Audacious (/usr/bin/audacious) — needs root, or a distro package:
install -m 755 build/lxlyrics.so /usr/lib/audacious/General/

# an Audacious built into <prefix> — no root needed:
install -m 755 build/lxlyrics.so <prefix>/lib/audacious/General/
```

There is **no per-user plugin directory** and no command-line or environment override for it:
`AudPath::PluginDir` is only ever the install dir above, and Audacious' option table
(`src/audacious/main.cc:74-98`) has no such flag. Audacious has to be **restarted** to dlopen the
plugin (`File → Settings... → Plugins` lists it afterwards).

`../../tools/install.sh --player audacious` builds the module, installs it into the detected
plugin directory and writes `[lx-lyrics] app_path`; because that directory is root-owned for a
distro Audacious, it prints the exact `sudo install` command instead of installing and exits
non-zero.

## Use

1. Open the Settings dialog's Plugins page — **File → Settings... → Plugins** (Qt) or **File →
   Settings → Plugins** (GTK); `Ctrl+P` opens the dialog — and enable **LX Lyrics**, once. Audacious
   starts every enabled general plugin at every player start and calls its `init()`/`cleanup()` on
   enable/disable (`plugin-init.cc:31-43`, `:160-176`, `:285-308`, reached from `aud_run()` at
   `runtime.cc:339-357`).
2. Play something. The lyrics window follows whichever player started playing last, and everything about it is the
   app's: show or hide it with the global shortcut (`Ctrl+Alt+L` unless the desktop assigned another),
   its close button or the tray icon, and find the settings in the tray icon's menu.

The plugin is connected for as long as it is enabled. If the app refuses the connection (a protocol
error) or cannot be started, the plugin logs it and stays idle until it is enabled again or Audacious
restarts; it never retries into the same error.

## Configuration

One key in `$XDG_CONFIG_HOME/audacious/config`, written by `../../tools/install.sh`:

| Key | Default | Meaning |
|---|---|---|
| `[lx-lyrics] app_path` | *(empty)* | Path to `lx-lyrics-app`; empty means "search `$PATH`". |

## How the session works

- **Feed** (`src/feed.c`, pure POSIX C — it never includes an Audacious header): two `pipe2()`
  pipes plus `fork()`/`execv()` of `<app_path> --player-feed`, the parent closing the child's ends.
  The app's **stderr is inherited, not piped**, so its log lines land on the player's own stderr (a
  terminal or journal) rather than in a pipe the plugin drains. The first line is
  `{"v":2,"action":"hello","host":"audacious","spectrum":true}`; every write goes through one mutex
  as `write()` + `'\n'`.
- **Reader thread**: blocks in `poll()` on the app's stdout with a 500 ms timeout. On timeout it
  emits the periodic `set_status` while playing; on data it parses `get_analyser_data_array` and
  `close_requested`, tolerating/skipping non-JSON lines loudly (a stray Qt stdout write must not
  break the feed). An analyser request is answered only because this adapter's `hello.spectrum` is
  `true`; the feed still guards it — a session spawned with `false` (the unit tests) treats the
  request as the §4/§7 violation it is rather than ignoring it, since a broken app would otherwise
  wait for a frame forever. Any other *well-formed* v2 violation is a protocol error too (§7): a
  missing/unsupported `v`, an unknown action or a line over 1 MiB is logged loudly and ends the
  session — the app's stdin is closed so it quits on EOF, the
  plugin stays enabled and idle, and nothing is respawned. Every write end is non-blocking with a
  bounded wait, so a stalled app can never wedge Audacious, and `SIGPIPE` is blocked around writes
  instead of being ignored process-wide. The feed object is reference-counted
  (`lx_feed_acquire`/`lx_feed_release`), because the app's analyser request is answered from the
  reader thread while the main thread writes.
- **Message mapping** (`src/plugin.cc`). Every hook is delivered on the program's **main thread**
  (see below), so no marshalling is needed for them:

  | Audacious hook / event | Feed line |
  |---|---|
  | `"playback begin"` (`playlist.cc:207`, also on a playing-position change, `:504`/`:1032`) | `set_info` + `set_play(ms)` (or `set_pause` when it starts paused) |
  | `"playback stop"` (`playlist.cc:209`, `:1037`) | `set_stop` |
  | `"playback pause"` / `"playback unpause"` (`playback.cc:484`) | `set_pause` / `set_play(ms)` |
  | `"playback seek"` (`playback.cc:268`, and the A-B/repeat loop at `:326`) | `set_play(ms)`, plus `set_pause` when the player is paused |
  | `"tuple change"` (`playback.cc:146`) | a fresh `set_info` for the playing track |
  | (spawn, §3) | `set_info` + state snapshot right after `hello` |

  A seek needs no heuristic: Audacious reports the event (`playback.cc:268`), unlike Rhythmbox. The
  seek is sent as `set_play` + `set_pause` while paused, because the app resumes its lyric timer on
  `set_play` (§5) and `LyricPlayer::play()` first resyncs the clock and selects the line at the seek
  target, after which `pause()` stops the timer again.
- **Threading**. `drct.h:29` warns that the `aud_drct_*` group is *"not thread safe"*, and the one
  getter this adapter needs for `path`, `aud_drct_get_filename()`, reaches the playlist lock
  (`drct.cc:67-71` → `Playlist::playing_playlist()`, `entry_filename()`). So **every** host call
  happens on the main thread — `init()`, the hook handlers above and a `TimerRate::Hz4` timer
  (`hook.h:56-93`, 250 ms, `timer.cc:27`) — which refreshes a mutex-guarded snapshot
  (state, position, sample rate, `path`, artist/title/album). The feed's reader thread only *reads*
  that snapshot, including for its 500 ms `set_status` clock; it never calls an `aud_*` function.
  This is also what upstream documents for the plugin type: *"Single-thread plugins: visualization,
  general, and interface. Functions provided by these plugins will only be called from the main
  thread"* (`plugin.h:78-79`).
  The session-end notifications from the reader thread hop back to the main thread through a
  `QueuedFunc` (`mainloop.h:29-45`), the host's own cross-thread mechanism — `event_queue()` is
  built on it (`eventqueue.cc:77`) and its registry is mutex-guarded (`mainloop.cc:39-45`).
- **`path`** is the playing entry's URI converted with `uri_to_filename(uri, false)`
  (`audstrings.h:95`), which yields the local path for a `file://` URI and *nothing* for any other
  scheme (`audstrings.cc:622-631`) — exactly the `""` of protocol §6 for a stream or a CD track.
- **Spectrum** (`src/spectrum.cc`, protocol §5). Audacious exposes its analyser to plugins: a
  general plugin may subclass the public `Visualizer` class (`visualizer.h:25-48`) and register it
  with the exported `aud_visualizer_add()` (`interface.h:53`). It asks for the `Freq` mask, so
  `render_freq()` hands it the 256 positive frequencies of the host's 512-sample FFT
  (`fft.cc:101-104`; "intensity of frequencies 1/512 … 256/512 of sample rate",
  `visualizer.h:38`). The frame pointer is only valid during the call, so the main-thread callback
  only copies it; the reader thread band-averages it into 128 log-spaced bands from 40 Hz to Nyquist
  and applies `byte = clamp(round(255 * log10(1 + magnitude * 255) / log10(256)), 0, 255)`.
  `hello.spectrum` is `true` because this registration is real API, not a guess. The declaration is
  a *capability* claim, and it is honest: `aud_visualizer_add()` is a `void` function that cannot
  fail, needs no playback running, and the session registers before it spawns. A frame can still be
  missing for a moment after the spawn — `LxSpectrum::read()` returns `false` until the host's vis
  runner has delivered a frame and the samplerate is known, and the request is then simply not
  answered — but that transient absence of data is not a capability lie, so it does not gate the
  declaration.
  Two consequences are worth knowing: registering a visualizer also switches the host's vis runner
  on for the whole session (`visualization.cc:34-41` → `vis-runner.cc:212-217`), and frames arrive
  from the host's 30 Hz vis timer (`vis-runner.cc:128`) on the main thread.
- **Not sent**: `set_lyric`/`set_offset` (this adapter has no lyric text and no offset control),
  `set_playbackRate` (libaudcore's public API has no playback
  rate at all — upstream's Speed and Pitch plugin is an *effect* that resamples, not a rate the host
  can report), and **`set_fullscreen`**: Audacious exposes no queryable fullscreen state —
  `libaudcore`'s public headers and the whole `audacious-plugins` tree contain no fullscreen API or
  hook — so the adapter omits the action instead of inventing one.

## Tests

`tests/feed_test.c` is hermetic: it compiles `feed.c` + `json.c`, spawns a POSIX shell stub as the
"app" (which logs every received line to `$LX_STUB_LOG` and prints the app→host lines itself) and
asserts the exact host→app bytes (`hello`, the snapshot, `set_info`, `set_status`, `set_play`,
`set_pause`, `open_settings`, `set_stop`), the periodic `set_status` cadence, the `close_requested`
read-back followed by the session ending with the child getting EOF and no respawn, the non-JSON
tolerance (including that the log carries only a bounded printable prefix), the 128-byte spectrum
rule, the no-session/exec-failure paths, each §7 protocol-error case (unsupported `v`, unknown
action, over-1 MiB line, and `get_analyser_data_array` against a `spectrum: false` hello → reported
once, the analyser callback never runs, the session ends with the app quitting on the EOF it was
sent; the same request against `spectrum: true` reaches the callback once and is answered), that a
failed write closes the app's stdin without leaking a descriptor, and that a
writer thread keeps working (as a no-op) while another thread stops the session. No Audacious
headers, player or display server needed:

```sh
cmake -B build -G Ninja -DAUDACIOUS_INCLUDE_DIR=/path/to/include && cmake --build build
ctest --test-dir build --output-on-failure
```

The concurrency case is worth running under sanitizers:
`-DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g"` plus the matching
`CMAKE_EXE_LINKER_FLAGS`/`CMAKE_SHARED_LINKER_FLAGS`; it reports a heap-use-after-free if a session
object is freed while a writer still holds a reference to it.

## Live end-to-end

1. Start Audacious, enable **LX Lyrics** on the Plugins page and play a track: the lyric window opens
   on that track.
2. Seek, pause, stop and change tracks; with the visualizer on in the app's settings, the bars move.
3. `ps` shows one `lx-lyrics-app --player-feed` whose parent is Audacious. Quit Audacious: that process
   is gone, and the window hides or moves on to another player.

## License

GPL-3.0-only (see the SPDX headers); it is an Audacious plugin and links against Audacious'
libaudcore.
