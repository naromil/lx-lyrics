/*
 * SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 LX Lyrics contributors.
 * Audacious adapter for the standalone lx-lyrics display: the plugin lives in
 * the player process, spawns the app as its direct child (feed.c) and pushes the
 * protocol v2 player feed described in docs/protocol.md. It reads no lyrics -
 * the app owns acquisition, parsing and rendering.
 *
 * The glue is C++ because libaudcore's plugin API is a C++ class hierarchy
 * (libaudcore/plugin.h:119 `class LIBAUDCORE_PUBLIC Plugin`, :498
 * `class LIBAUDCORE_PUBLIC GeneralPlugin`). The transport (feed.c, json.c) stays
 * pure POSIX C and never includes an Audacious header.
 */

#include <libaudcore/audstrings.h>
#include <libaudcore/drct.h>
#include <libaudcore/hook.h>
#include <libaudcore/i18n.h>
#include <libaudcore/mainloop.h>
#include <libaudcore/plugin.h>
#include <libaudcore/runtime.h>
#include <libaudcore/tuple.h>

#include "feed.h"
#include "spectrum.h"

#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/** Where lx-lyrics-app lives when it is not on $PATH (audacious.conf). Written
 * by tools/install.sh. */
#define LX_CONF_SECTION "lx-lyrics"
#define LX_CONF_APP_PATH "app_path"
/** Name reported in `hello.host`. */
#define LX_HOST_NAME "audacious"
/** The display app, resolved on $PATH when the config key is empty. */
#define LX_APP_NAME "lx-lyrics-app"
/** Metadata values are copied out of the playback tuple into buffers this big. */
#define LX_META_SIZE 1024
/** The session-end reason the feed thread hands to the main thread. */
#define LX_REASON_SIZE 160

/*
 * The playback snapshot.
 *
 * drct.h:27 warns that the aud_drct_* group is "not thread safe" — and the one
 * getter this adapter needs for `path`, aud_drct_get_filename(), reaches the
 * playlist lock (drct.cc:67-71 -> Playlist::playing_playlist(),
 * entry_filename()) — so every host call happens on the main thread: init(), the
 * hook handlers and the Hz4 timer below. The feed's reader thread (which owns
 * the 500 ms `set_status` clock) only reads this copy.
 */
struct LxSnapshot {
  bool playing;
  bool paused;
  int64_t played_time_ms;
  int samplerate;
  char path[PATH_MAX];
  char singer[LX_META_SIZE];
  char name[LX_META_SIZE];
  char album[LX_META_SIZE];
};

static pthread_mutex_t snapshot_lock = PTHREAD_MUTEX_INITIALIZER;
static LxSnapshot snapshot;

static void copy_meta(const Tuple& tuple, Tuple::Field field, char* value, size_t value_size)
{
  const String text = tuple.get_str(field);
  snprintf(value, value_size, "%s", text ? (const char*)text : "");
}

/* Fills @p out from the host. Main thread only. */
static void snapshot_take(LxSnapshot* out)
{
  memset(out, 0, sizeof(*out));
  out->playing = aud_drct_get_playing();
  out->paused = aud_drct_get_paused();
  out->played_time_ms = aud_drct_get_time();
  int bitrate = 0;
  int channels = 0;
  aud_drct_get_info(bitrate, out->samplerate, channels);
  if (!out->playing) {
    return;
  }
  /* The playlist holds a URI; `path` must be a local filesystem path, and
   * uri_to_filename() returns nothing at all for a non-file scheme
   * (audstrings.cc:622-637), which is exactly the "" of protocol.md §6 for a
   * stream or a CD track. */
  StringBuf path = uri_to_filename(aud_drct_get_filename(), false);
  if (path.len() > 0 && (size_t)path.len() < sizeof(out->path)) {
    snprintf(out->path, sizeof(out->path), "%s", (const char*)path);
  }
  const Tuple tuple = aud_drct_get_tuple();
  copy_meta(tuple, Tuple::Artist, out->singer, sizeof(out->singer));
  copy_meta(tuple, Tuple::Title, out->name, sizeof(out->name));
  copy_meta(tuple, Tuple::Album, out->album, sizeof(out->album));
}

static void snapshot_read(LxSnapshot* out)
{
  pthread_mutex_lock(&snapshot_lock);
  *out = snapshot;
  pthread_mutex_unlock(&snapshot_lock);
}

/* The Plugins row's information button. Plain text: the Qt and GTK frontends
 * render markup differently. */
static const char lx_about[] =
  N_("Connects Audacious to the LX Lyrics app, which shows the playing track's lyrics.\n\n"
     "There is nothing to set up here: the app has its own settings, shortcut and tray icon.");

/*
 * The plugin: a session with the lyrics app for as long as it is enabled. An
 * enabled general plugin is started at every player start (plugin-init.cc:156-176
 * start_plugins -> start_plugins_two, called from aud_run() at runtime.cc:343)
 * and stopped on disable and at shutdown (plugin-init.cc:31-43, :305-306).
 * When the app ends the session itself (a protocol error, §7) the plugin stays
 * enabled and idle until it is started again; it never respawns.
 */
class LxLyrics : public GeneralPlugin {
public:
  static constexpr PluginInfo info = {
    N_("LX Lyrics"), // name
    "lx-lyrics",     // gettext domain (no catalogue: the name is used verbatim)
    lx_about,        // about: the Plugins row's information button (see lx_about)
    nullptr,         // no preferences page: the app owns every setting
    0,               // flags: no main-loop restriction, this module uses neither GLib nor Qt
  };

  LxLyrics();

  bool init() override;
  void cleanup() override;

private:
  /* Playback hooks. All of them are delivered on the main thread. */
  static void on_playback_begin(void* data, void* user);
  static void on_playback_stop(void* data, void* user);
  static void on_playback_pause(void* data, void* user);
  static void on_playback_unpause(void* data, void* user);
  static void on_playback_seek(void* data, void* user);
  static void on_tuple_change(void* data, void* user);
  /* Feed callbacks. analyser_data_requested runs on the reader thread; the rest
   * arrive there too and only queue. */
  static void on_analyser_data_requested(lx_feed_t* feed, void* userdata);
  static void on_protocol_error(lx_feed_t* feed, void* userdata, const char* reason);
  static void on_session_ended(lx_feed_t* feed, void* userdata);
  static bool on_sample_status(lx_feed_t* feed, void* userdata, bool* is_play,
                               int64_t* played_time_ms);

  void start_session();
  void stop_session();
  void refresh();
  void push_info();
  void push_state();
  /* Host hooks + snapshot clock + analyser: registered only during a session. */
  void attach_hooks();
  void detach_hooks();
  bool resolve_app_path(char* path, size_t path_size);
  Timer<LxLyrics> m_timer;
  QueuedFunc m_end_queued;
  LxSpectrum m_spectrum;
  lx_feed_t* m_feed = nullptr;
};

/* The loader looks this symbol up by name (plugin-load.cc:75) and reads
 * magic/version/type straight out of it (plugin-load.cc:78-91); the module
 * basename becomes the plugin's id. audacious-plugins exports it the same way,
 * with EXPORT = __attribute__((visibility("default"))) (their meson.build:151-155). */
__attribute__((visibility("default"))) LxLyrics aud_plugin_instance;

LxLyrics::LxLyrics()
  : GeneralPlugin(info, false)
  , m_timer(TimerRate::Hz4, this, &LxLyrics::refresh)
{
}

/* ------------------------------------------------------------------ pushing */

void LxLyrics::refresh()
{
  LxSnapshot taken;
  snapshot_take(&taken);
  pthread_mutex_lock(&snapshot_lock);
  snapshot = taken;
  pthread_mutex_unlock(&snapshot_lock);
  m_spectrum.set_samplerate(taken.samplerate);
}

void LxLyrics::push_info()
{
  if (!m_feed) {
    return;
  }
  LxSnapshot current;
  snapshot_read(&current);
  /* The adapter carries no lyrics: the lyric keys stay empty so the app
   * acquires them from `path` (sidecar first, then embedded tags). */
  lx_feed_send_info(m_feed, current.path, current.singer, current.name, current.album,
                    current.playing && !current.paused, current.played_time_ms);
}

void LxLyrics::push_state()
{
  if (!m_feed) {
    return;
  }
  LxSnapshot current;
  snapshot_read(&current);
  if (current.playing && !current.paused) {
    lx_feed_send_play(m_feed, current.played_time_ms);
  } else if (current.playing) {
    lx_feed_send_pause(m_feed);
  } else {
    lx_feed_send_stop(m_feed);
  }
}

/* -------------------------------------------------------------- hook mapping */

/* "playback begin": a track starts playing — the playlist fires it from
 * Playlist::process_pending_update() (playlist.cc:207), both when playback
 * starts and when the playing position changes (playlist.cc:504/1032). */
void LxLyrics::on_playback_begin(void* data, void* user)
{
  (void)data;
  (void)user;
  if (!aud_plugin_instance.m_feed) {
    return;
  }
  aud_plugin_instance.refresh();
  aud_plugin_instance.push_info();
  aud_plugin_instance.push_state();
}

/* "playback stop" (playlist.cc:209/1037): playback stopped, clear the lyric. */
void LxLyrics::on_playback_stop(void* data, void* user)
{
  (void)data;
  (void)user;
  if (!aud_plugin_instance.m_feed) {
    return;
  }
  aud_plugin_instance.refresh();
  lx_feed_send_stop(aud_plugin_instance.m_feed);
}

/* "playback pause"/"playback unpause" (playback.cc:484). */
void LxLyrics::on_playback_pause(void* data, void* user)
{
  (void)data;
  (void)user;
  if (!aud_plugin_instance.m_feed) {
    return;
  }
  aud_plugin_instance.refresh();
  lx_feed_send_pause(aud_plugin_instance.m_feed);
}

void LxLyrics::on_playback_unpause(void* data, void* user)
{
  (void)data;
  (void)user;
  if (!aud_plugin_instance.m_feed) {
    return;
  }
  aud_plugin_instance.refresh();
  LxSnapshot current;
  snapshot_read(&current);
  lx_feed_send_play(aud_plugin_instance.m_feed, current.played_time_ms);
}

/*
 * "playback seek": a seek took effect — request_seek() queues it (playback.cc:268)
 * and so does the A-B/repeat loop (playback.cc:326). There is no need for the
 * Rhythmbox-style "a jump of a second is a seek" heuristic, the host reports the
 * event. The app resumes its lyric timer on set_play (§5), so a seek while
 * paused is followed by set_pause: LyricPlayer::play() resyncs its clock and
 * selects the line at the seek target, pause() then stops the timer again.
 */
void LxLyrics::on_playback_seek(void* data, void* user)
{
  (void)data;
  (void)user;
  if (!aud_plugin_instance.m_feed) {
    return;
  }
  aud_plugin_instance.refresh();
  LxSnapshot current;
  snapshot_read(&current);
  lx_feed_send_play(aud_plugin_instance.m_feed, current.played_time_ms);
  if (current.paused) {
    lx_feed_send_pause(aud_plugin_instance.m_feed);
  }
}

/* "tuple change" (playback.cc:146): the playback tuple was updated — a tag edit
 * or the metadata a decoder reports late. Only the playing track is pushed. */
void LxLyrics::on_tuple_change(void* data, void* user)
{
  (void)data;
  (void)user;
  if (!aud_plugin_instance.m_feed) {
    return;
  }
  aud_plugin_instance.refresh();
  LxSnapshot current;
  snapshot_read(&current);
  if (current.playing) {
    aud_plugin_instance.push_info();
  }
}

/* ---------------------------------------------------------- feed callbacks */

void LxLyrics::on_analyser_data_requested(lx_feed_t* feed, void* userdata)
{
  (void)userdata;
  uint8_t frame[LX_FEED_SPECTRUM_BYTES];
  if (aud_plugin_instance.m_spectrum.read(frame, sizeof(frame))) {
    lx_feed_send_spectrum(feed, frame, sizeof(frame));
  }
}

/* The app threw this feed out (§7) or is gone. Both arrive on the reader
 * thread, which must not stop the feed it runs in: hop to the main thread, where
 * every aud_* call belongs too. QueuedFunc is the host's own cross-thread
 * mechanism (eventqueue.cc:71-78, mainloop.cc:70-71). */
void LxLyrics::on_protocol_error(lx_feed_t* feed, void* userdata, const char* reason)
{
  AUDERR("lx-lyrics: the app violated the protocol (%s)\n", reason ? reason : "unknown");
  on_session_ended(feed, userdata);
}

void LxLyrics::on_session_ended(lx_feed_t* feed, void* userdata)
{
  (void)feed;
  (void)userdata;
  aud_plugin_instance.m_end_queued.queue([]() {
    if (aud_plugin_instance.m_feed) {
      AUDWARN("lx-lyrics: the lyrics app ended the session\n");
      aud_plugin_instance.stop_session();
    }
  });
}

/*
 * The periodic `set_status` source, called on the feed's reader thread every
 * LX_FEED_STATUS_INTERVAL_MS. It reads the snapshot the main thread refreshes at
 * Hz4 (250 ms) — the reader thread never calls an aud_* function itself.
 */
bool LxLyrics::on_sample_status(lx_feed_t* feed, void* userdata, bool* is_play,
                                int64_t* played_time_ms)
{
  (void)feed;
  (void)userdata;
  LxSnapshot current;
  snapshot_read(&current);
  if (!current.playing || current.paused) {
    return false;
  }
  *is_play = true;
  *played_time_ms = current.played_time_ms;
  return true;
}

/* -------------------------------------------------------------- session I/O */

/* Main thread only, like stop_session(). */
void LxLyrics::start_session()
{
  char app_path[PATH_MAX];
  if (!resolve_app_path(app_path, sizeof(app_path))) {
    AUDERR("lx-lyrics: %s not found; install it or set \"%s\" in the [%s] section of "
           "$XDG_CONFIG_HOME/audacious/config\n",
           LX_APP_NAME, LX_CONF_APP_PATH, LX_CONF_SECTION);
    return;
  }

  /* Before the spawn, so that hello.spectrum is honest: it claims that this
   * session can answer analyser requests (§4), and attach_hooks() registers the
   * visualizer that does. That a frame is not ready yet is no lie. */
  attach_hooks();
  const lx_feed_callbacks_t callbacks = {
    .analyser_data_requested = on_analyser_data_requested,
    .close_requested = on_session_ended,
    .protocol_error = on_protocol_error,
    .child_exited = on_session_ended,
    .sample_status = on_sample_status,
  };
  m_feed = lx_feed_spawn(app_path, LX_HOST_NAME, true, &callbacks, nullptr);
  if (!m_feed) {
    AUDERR("lx-lyrics: cannot spawn %s\n", app_path);
    detach_hooks();
    return;
  }
  AUDINFO("lx-lyrics: connected to the lyrics app (%s)\n", app_path);

  /* What is already playing (protocol.md §3). */
  refresh();
  push_info();
  push_state();
}

void LxLyrics::stop_session()
{
  if (!m_feed) {
    return;
  }
  detach_hooks(); /* No frame or playback event may arrive during the teardown. */
  lx_feed_stop(m_feed);
  m_feed = nullptr;
  /* The reader thread reports child_exited while lx_feed_stop() joins it. */
  m_end_queued.stop();
}

void LxLyrics::attach_hooks()
{
  hook_associate("playback begin", on_playback_begin, nullptr);
  hook_associate("playback stop", on_playback_stop, nullptr);
  hook_associate("playback pause", on_playback_pause, nullptr);
  hook_associate("playback unpause", on_playback_unpause, nullptr);
  hook_associate("playback seek", on_playback_seek, nullptr);
  hook_associate("tuple change", on_tuple_change, nullptr);
  m_timer.start();
  m_spectrum.start();
}

void LxLyrics::detach_hooks()
{
  /* Unregister the analyser before the feed goes away, so no frame can arrive
   * while the feed is released. */
  m_spectrum.stop();
  m_timer.stop();
  hook_dissociate("playback begin", on_playback_begin);
  hook_dissociate("playback stop", on_playback_stop);
  hook_dissociate("playback pause", on_playback_pause);
  hook_dissociate("playback unpause", on_playback_unpause);
  hook_dissociate("playback seek", on_playback_seek);
  hook_dissociate("tuple change", on_tuple_change);
}

/* Looks @p name up on $PATH. Main thread only (getenv()); returns false and
 * writes "" when nothing executable was found. */
static bool find_on_path(const char* name, char* path, size_t path_size)
{
  const char* search = getenv("PATH");
  if (!search) {
    return false;
  }
  const size_t name_size = strlen(name) + 1;
  for (const char* dir = search; *dir;) {
    const char* end = strchr(dir, ':');
    const size_t dir_len = end ? (size_t)(end - dir) : strlen(dir);
    if (dir_len > 0 && dir_len + 1 + name_size <= path_size) {
      memcpy(path, dir, dir_len);
      path[dir_len] = '/';
      memcpy(path + dir_len + 1, name, name_size);
      if (access(path, X_OK) == 0) {
        return true;
      }
    }
    if (!end) {
      break;
    }
    dir = end + 1;
  }
  path[0] = '\0';
  return false;
}

/* The "[lx-lyrics] app_path" config key when set, otherwise lx-lyrics-app on
 * $PATH. Main thread only (aud_get_str() is part of the host's config API). */
bool LxLyrics::resolve_app_path(char* path, size_t path_size)
{
  const String configured = aud_get_str(LX_CONF_SECTION, LX_CONF_APP_PATH);
  const char* text = configured;
  if (text && text[0] != '\0') {
    snprintf(path, path_size, "%s", text);
    return true;
  }
  return find_on_path(LX_APP_NAME, path, path_size);
}

/* ------------------------------------------------------------- plugin entry */

bool LxLyrics::init()
{
  start_session();
  return true; /* Without the app the plugin stays enabled and idle. */
}

void LxLyrics::cleanup()
{
  stop_session();
}
