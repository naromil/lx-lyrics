# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 naromil
#
# Rhythmbox adapter: the player half of the lx-lyrics player feed.
#
# It observes RBShellPlayer through the plugin API, spawns the display app as a direct
# child and streams newline-delimited v2 JSON to the child's stdin. Acquisition, parsing
# and rendering all belong to the app; Rhythmbox has no analyser API (the visualizer
# plugin was removed in 2017), so the handshake declares `spectrum: false`.
#
# Nothing here imports Rhythmbox's shared `rb` plugin (the `RB` typelib below comes from
# librhythmbox-core, not from `rb`), so `lxlyrics.plugin` declares no `Depends=`. Adding
# one back would make libpeas report the dependency instead of the real problem when a
# prerequisite is missing — see the README.

import json
import os

import gi

gi.require_version("Peas", "1.0")
gi.require_version("RB", "3.0")
# pygobject requires the version pins above to run before this import, so it cannot be
# hoisted to the top of the file.
from gi.repository import Gio, GLib, GObject, Peas, RB  # noqa: E402

PROTOCOL_VERSION = 2
HOST_NAME = "rhythmbox"
APP_ARGUMENT = "--player-feed"

# One `set_status` per 500 ms of playback. A jump of a second or more in the elapsed
# clock cannot be normal progress, so it is read as a user seek: Rhythmbox has no seek
# signal (same heuristic as the upstream webremote plugin).
STATUS_INTERVAL_NS = 500 * 1000 * 1000
SEEK_THRESHOLD_NS = 1000 * 1000 * 1000
NS_PER_MS = 1000 * 1000

# How long a child gets to exit on its own after its stdin is closed (protocol §2) before
# it is killed: the app flushes its debounced settings on the way out.
STOP_GRACE_MS = 1000

# Lines queued for a child that is not draining. Past this the oldest stale lines are
# dropped: the newest `set_info`/`set_play`/`set_status` supersede them, and a stalled app
# must not grow the plugin's memory.
MAX_PENDING_LINES = 64

# Protocol §2/§7: a line over 1 MiB is a protocol error. The cap counts the line's bytes
# without its newline, which is the same count the app and the other adapters use.
MAX_LINE_BYTES = 1024 * 1024

# The app's stdout is read in bounded chunks and assembled into lines here. PyGObject does
# not expose the `length` argument of `g_data_input_stream_read_upto_async()` (verified on
# PyGObject 3.58/GLib 2.90: the wrapper takes stop_chars only), so `read_upto_async()`
# itself would still grow GLib's buffer without bound before a newline arrives. A bounded
# `read_bytes_async()` accumulator keeps the cap in our hands and the main loop free.
READ_CHUNK_BYTES = 64 * 1024

CONFIG_GROUP = "lx-lyrics"
DEFAULT_APP_PATH = "lx-lyrics-app"



def config_file_path():
    """`$XDG_CONFIG_HOME/lx-lyrics/rhythmbox.conf` (never touching Rhythmbox's own files)."""
    base = os.environ.get("XDG_CONFIG_HOME")
    if not base:
        base = os.path.join(os.path.expanduser("~"), ".config")
    return os.path.join(base, "lx-lyrics", "rhythmbox.conf")


def _playing_time_ms(player):
    """Position in milliseconds.

    `rb_shell_player_get_playing_time()` introspects as `(success, seconds)` and raises
    while nothing is playing.
    """
    try:
        _success, seconds = player.get_playing_time()
    except (GLib.Error, TypeError, ValueError):
        return 0
    return int(seconds) * 1000


def _is_playing(player):
    """`rb_shell_player_get_playing()` introspects as `(success, playing)`."""
    try:
        _success, playing = player.get_playing()
    except (GLib.Error, TypeError, ValueError):
        return False
    return bool(playing)


def _entry_string(entry, prop):
    """A RhythmDB string property, empty when the entry has none."""
    if entry is None:
        return ""
    try:
        value = entry.get_string(prop)
    except (KeyError, TypeError):
        return ""
    return value or ""


def _entry_uri(entry):
    if entry is None:
        return ""
    try:
        uri = entry.get_playback_uri()
    except (AttributeError, TypeError):
        return ""
    return uri or ""


def _path_from_uri(uri):
    """Local filesystem path of a playback uri, empty for anything non-local."""
    if not uri:
        return ""
    try:
        path, _host = GLib.filename_from_uri(uri)
    except (GLib.Error, TypeError, ValueError):
        print("lxlyrics: no local path for %r" % uri)
        return ""
    return path or ""


def _info_line(path, singer, name, album, is_play, played_time_ms):
    """A `set_info` line. The host sends no lyrics: the app reads the file at `path`."""
    return {
        "v": PROTOCOL_VERSION,
        "action": "set_info",
        "path": path,
        "singer": singer,
        "name": name,
        "album": album,
        "lrc": "",
        "tlrc": "",
        "rlrc": "",
        "lxlrc": "",
        "isPlay": bool(is_play),
        "played_time": int(played_time_ms),
    }


def configured_app_path():
    """Where the app lives when it is not on $PATH; written by tools/install.sh.

    A plain key file: `Gio.Settings` would mean shipping and compiling a schema.
    """
    keyfile = GLib.KeyFile.new()
    try:
        keyfile.load_from_file(config_file_path(), GLib.KeyFileFlags.NONE)
        return keyfile.get_string(CONFIG_GROUP, "app-path") or DEFAULT_APP_PATH
    except GLib.Error:
        return DEFAULT_APP_PATH


def _safe_text(value):
    """`value` as UTF-8-encodable text: GObject strings can carry lone surrogates.

    A file name that is not valid UTF-8 is decoded with `surrogateescape`, so text taken
    from Rhythmbox may hold characters that no UTF-8 encoder accepts — and PyGObject
    marshals every string handed to a C function as strict UTF-8, `print()` included.
    """
    if not isinstance(value, str):
        value = str(value)
    return value.encode("utf-8", "replace").decode("utf-8")


def _line_bytes(message):
    """One protocol line as UTF-8 bytes, replacing what UTF-8 cannot carry.

    The wire is UTF-8 (protocol §6), so an unencodable character is replaced — loudly,
    naming the track — rather than raising inside a signal handler and losing the update.
    """
    line = json.dumps(message, ensure_ascii=False, separators=(",", ":")) + "\n"
    try:
        return line.encode("utf-8")
    except UnicodeEncodeError:
        label = message.get("name") or message.get("path") or message.get("action") or "?"
        print("lxlyrics: replacing unencodable characters for %s" % _safe_text(label))
        return line.encode("utf-8", "replace")


class FeedWriter:
    """The app process and the host end of the feed.

    GLib allows only one async write per stream: a second one fails with
    `G_IO_ERROR_PENDING`, so writes are queued here and pumped one at a time, which is
    also what keeps `hello` ahead of the first snapshot. Reads are armed one at a time
    for the same reason, so neither direction ever blocks Rhythmbox's main loop.

    The child's stdin is non-blocking, so a child that stops draining leaves the pending
    write waiting for `POLLOUT` instead of parking the main loop, and the queue is capped
    at `MAX_PENDING_LINES` so such a child cannot grow the plugin's memory either.
    """

    def __init__(self, app_path, on_line, on_exit):
        self.app_path = app_path
        self.on_line = on_line
        self.on_exit = on_exit
        self.proc = None
        self.stdin = None
        self.stdout = None
        self.pending = []
        self.line_buffer = bytearray()
        self.writing = False
        self.child_exited = False
        self.stalled = False

    def start(self):
        """Spawn the app and write the handshake. Raises GLib.Error if it cannot run."""
        flags = Gio.SubprocessFlags.STDIN_PIPE | Gio.SubprocessFlags.STDOUT_PIPE
        self.proc = Gio.Subprocess.new([self.app_path, APP_ARGUMENT], flags)
        self.stdin = self.proc.get_stdin_pipe()
        # A blocking pipe parks the main loop inside `write_bytes_async` as soon as the app
        # stops draining; with a non-blocking fd GIO's pollable path waits for POLLOUT.
        os.set_blocking(self.stdin.get_fd(), False)
        self.stdout = Gio.DataInputStream.new(self.proc.get_stdout_pipe())
        self.send({"v": PROTOCOL_VERSION, "action": "hello", "host": HOST_NAME, "spectrum": False})
        self.read_line()

    def send(self, message):
        if self.stdin is None:
            return
        self.pending.append(_line_bytes(message))
        overflow = len(self.pending) - MAX_PENDING_LINES
        if overflow > 0:
            # Never drop the line being written (its remaining bytes are tracked here) or
            # the handshake that leads the queue — the app rejects anything before `hello`.
            first = 1 if self.writing else 0
            del self.pending[first : first + overflow]
            if not self.stalled:
                self.stalled = True
                print("lxlyrics: the app is not reading; dropping stale lines")
        self._write_next()

    def read_line(self):
        if self.stdout is None:
            return
        self.stdout.read_bytes_async(
            READ_CHUNK_BYTES, GLib.PRIORITY_DEFAULT, None, self._line_read
        )

    def stop(self, force=False):
        """End the feed and drop the pipes.

        The child is told to go the protocol's way — its stdin is closed, which is EOF and
        makes the app quit immediately (§2), flushing its debounced settings — and it is
        force-killed only if it has not exited within `STOP_GRACE_MS`. `force` skips the
        grace period, for a child that is already gone or has broken the protocol.
        """
        proc, self.proc = self.proc, None
        stdin, self.stdin = self.stdin, None
        self.stdout = None
        self.pending = []
        self.line_buffer.clear()
        self.on_line = None
        self.on_exit = None
        if proc is None:
            return
        if stdin is not None:
            try:
                stdin.close()
            except GLib.Error as err:
                # G_IO_ERROR_PENDING means an async write is still armed because the app
                # stopped draining; GLib refuses to close such a stream. That is not a
                # failure — the pipe goes away with the child, which the grace window below
                # kills anyway — so only a real close error is worth reporting.
                if not err.matches(Gio.io_error_quark(), Gio.IOErrorEnum.PENDING):
                    print("lxlyrics: closing the app's stdin failed: %s" % err)
        if force:
            proc.force_exit()
            return
        # The wait completes when the child is gone; until then the grace window runs.
        self.child_exited = False
        proc.wait_async(None, self._child_exited)
        GLib.timeout_add(STOP_GRACE_MS, self._kill_lingering, proc)

    def _child_exited(self, _proc, _result):
        """The child exited inside its grace window: nothing left to kill."""
        self.child_exited = True

    def _kill_lingering(self, proc):
        """A child that ignored its stdin EOF gets killed, once."""
        if not self.child_exited:
            proc.force_exit()
        return GLib.SOURCE_REMOVE

    def _write_next(self):
        if self.writing or not self.pending or self.stdin is None:
            return
        self.writing = True
        self.stdin.write_bytes_async(
            GLib.Bytes.new(self.pending[0]),
            GLib.PRIORITY_DEFAULT,
            None,
            self._write_done,
        )

    def _write_done(self, stream, result):
        self.writing = False
        try:
            written = stream.write_bytes_finish(result)
        except GLib.Error as err:
            if self.stdin is not None:
                # The pipe is gone, so the child is too: end the session (which kills it)
                # rather than leaving a half-dead one.
                print("lxlyrics: writing to the app failed: %s" % err)
                self._finished()
            return
        if self.pending:
            if written < len(self.pending[0]):
                # A full pipe takes part of a line: the rest stays at the head, so two
                # lines can never interleave.
                self.pending[0] = self.pending[0][written:]
            else:
                self.pending.pop(0)
        if not self.pending:
            self.stalled = False
        self._write_next()

    def _line_read(self, stream, result):
        if self.stdout is None:
            return
        try:
            chunk = stream.read_bytes_finish(result)
        except GLib.Error as err:
            print("lxlyrics: reading from the app failed: %s" % err)
            self._finished()
            return
        data = chunk.get_data() if chunk is not None else b""
        if not data:
            # EOF. A final line without its newline is delivered like the old line reader
            # did, then the session ends.
            if self.line_buffer:
                line = bytes(self.line_buffer)
                self.line_buffer.clear()
                if not self._deliver_line(line):
                    return
            self._finished()
            return
        self.line_buffer += data
        if not self._process_lines():
            return
        self.read_line()

    def _process_lines(self):
        """Deliver every complete line buffered so far. False when the feed has ended."""
        buffer = self.line_buffer
        while True:
            newline = buffer.find(b"\n")
            if newline < 0:
                break
            line = bytes(buffer[:newline])
            del buffer[: newline + 1]
            if not self._deliver_line(line):
                return False
        # §7: a line still without a newline cannot grow past the cap. Exactly cap bytes
        # are fine — the next chunk decides whether it ends here or is an over-cap line.
        if len(buffer) > MAX_LINE_BYTES:
            self.fail(
                "app→host line is %d bytes without a newline (over the %d cap)"
                % (len(buffer), MAX_LINE_BYTES)
            )
            return False
        return True

    def _deliver_line(self, line):
        """One complete app→host line: cap first, then strict UTF-8, then the handler."""
        if len(line) > MAX_LINE_BYTES:
            self.fail("app→host line is %d bytes (over the %d cap)" % (len(line), MAX_LINE_BYTES))
            return False
        try:
            text = line.decode("utf-8")
        except UnicodeDecodeError as err:
            self.fail("app→host line is not valid UTF-8: %s" % err)
            return False
        if self.on_line is not None:
            self.on_line(text)
        # A handler that ended the feed (protocol error, child gone) must not re-arm.
        return self.stdout is not None

    def _finished(self):
        """The child is gone: drop the pipes and report it exactly once."""
        on_exit, self.on_exit = self.on_exit, None
        self.stop(force=True)
        if on_exit is not None:
            on_exit()

    def fail(self, reason):
        """A protocol error from the child (§7): log loudly, end the session, no respawn."""
        print("lxlyrics: protocol error from the app: %s" % reason)
        self._finished()


class LyricsSession:
    """Maps Rhythmbox playback events onto v2 feed lines."""

    def __init__(self, player, app_path, on_exit):
        self.player = player
        self.app_path = app_path
        self.on_exit = on_exit
        self.feed = None
        self.signal_ids = []
        self.last_status_ns = None
        self.last_elapsed_ns = None

    def start(self):
        """Spawn the app and start streaming. False if the app cannot be run."""
        self.feed = FeedWriter(self.app_path, self._app_line, self._app_exited)
        try:
            self.feed.start()
        except GLib.Error as err:
            print("lxlyrics: cannot run %s: %s" % (self.app_path, err))
            self.feed = None
            return False
        self.signal_ids = [
            self.player.connect("playing-changed", self._playing_changed),
            self.player.connect("playing-song-changed", self._playing_song_changed),
            self.player.connect("playing-uri-changed", self._playing_uri_changed),
            self.player.connect("elapsed-nano-changed", self._elapsed_nano_changed),
        ]
        # `hello` is already queued, so the app reads the snapshot after the handshake.
        self._push_info(self.player.get_playing_entry())
        return True

    def stop(self):
        player, self.player = self.player, None
        if player is not None:
            for signal_id in self.signal_ids:
                player.disconnect(signal_id)
        self.signal_ids = []
        feed, self.feed = self.feed, None
        if feed is not None:
            feed.stop()

    def _send(self, message):
        if self.feed is not None:
            self.feed.send(message)

    def _app_line(self, line):
        line = line.strip()
        if not line:
            return
        try:
            message = json.loads(line)
        except ValueError:
            # stdout carries protocol lines only; stray non-JSON output is skipped, loudly
            # (a Qt component writing to stdout must not break the feed).
            print("lxlyrics: ignoring non-JSON line from the app: %s" % line)
            return
        if not isinstance(message, dict) or message.get("v") != PROTOCOL_VERSION:
            # §9: a message with an unsupported `v` is a protocol error, never half-accepted.
            self._app_protocol_error("unsupported message %s" % line)
            return
        action = message.get("action")
        if action == "close_requested":
            # Only an app older than the tray icon says this: its window was closed.
            self.on_exit()
        else:
            # §7: an unknown action ends the session. That covers
            # `get_analyser_data_array`, which §4 forbids from a host that declared
            # `spectrum: false`.
            self._app_protocol_error("unknown app action %r" % (action,))

    def _app_protocol_error(self, reason):
        """§7: log loudly and end the session, never respawning."""
        if self.feed is not None:
            self.feed.fail(reason)

    def _app_exited(self):
        print("lxlyrics: the app exited")
        self.on_exit()

    def _playing_changed(self, _player, playing):
        if playing:
            self._send(
                {
                    "v": PROTOCOL_VERSION,
                    "action": "set_play",
                    "time": _playing_time_ms(self.player),
                }
            )
        else:
            self._send({"v": PROTOCOL_VERSION, "action": "set_pause"})

    def _playing_song_changed(self, _player, entry):
        self._push_info(entry)

    def _playing_uri_changed(self, _player, uri):
        # The uri can change before the entry is in place; the uri alone still gives the
        # app a path, and `playing-song-changed` fills in the metadata next.
        entry = self.player.get_playing_entry() if uri else None
        self._push_info(entry, uri)

    def _push_info(self, entry, uri=None):
        self.last_status_ns = None
        self.last_elapsed_ns = None
        if entry is None and not uri:
            self._send(_info_line("", "", "", "", False, 0))
            self._send({"v": PROTOCOL_VERSION, "action": "set_stop"})
            return
        path = _path_from_uri(_entry_uri(entry) or uri)
        self._send(
            _info_line(
                path,
                _entry_string(entry, RB.RhythmDBPropType.ARTIST),
                _entry_string(entry, RB.RhythmDBPropType.TITLE),
                _entry_string(entry, RB.RhythmDBPropType.ALBUM),
                _is_playing(self.player),
                _playing_time_ms(self.player),
            )
        )

    def _elapsed_nano_changed(self, _player, elapsed_ns):
        elapsed_ns = int(elapsed_ns)
        previous_ns, self.last_elapsed_ns = self.last_elapsed_ns, elapsed_ns
        if previous_ns is not None and abs(elapsed_ns - previous_ns) >= SEEK_THRESHOLD_NS:
            self.last_status_ns = elapsed_ns
            self._send(
                {
                    "v": PROTOCOL_VERSION,
                    "action": "set_play",
                    "time": elapsed_ns // NS_PER_MS,
                }
            )
            return
        if (
            self.last_status_ns is None
            or abs(elapsed_ns - self.last_status_ns) >= STATUS_INTERVAL_NS
        ):
            self.last_status_ns = elapsed_ns
            self._send(
                {
                    "v": PROTOCOL_VERSION,
                    "action": "set_status",
                    "isPlay": _is_playing(self.player),
                    "played_time": elapsed_ns // NS_PER_MS,
                }
            )


class LxLyrics(GObject.Object, Peas.Activatable):
    """The activatable: connected to the lyrics app for as long as it is enabled.

    It has no menu item, shortcut or settings; the app owns all of them. When the app
    ends the session (a protocol error, or it is gone) the plugin stays idle until it is
    activated again: it never respawns into the same error.
    """

    __gtype_name__ = "LxLyrics"

    object = GObject.property(type=GObject.Object)

    def __init__(self):
        GObject.Object.__init__(self)
        self.session = None

    def do_activate(self):
        session = LyricsSession(
            self.object.props.shell_player, configured_app_path(), self._end_session
        )
        if session.start():
            self.session = session

    def do_deactivate(self):
        # The session holds the shell player, and a reference kept past deactivate keeps
        # Rhythmbox from exiting.
        self._end_session()

    def _end_session(self):
        session, self.session = self.session, None
        if session is not None:
            session.stop()
