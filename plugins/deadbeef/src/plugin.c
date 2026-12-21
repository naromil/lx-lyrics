/*
 * SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 LX Lyrics contributors.
 * DeaDBeeF adapter for the standalone lx-lyrics display: the plugin lives in the
 * player process, spawns the app as its direct child (feed.c) and pushes the
 * protocol v2 player feed described in docs/protocol.md. It has no
 * settings, menu item or shortcut of its own: the app owns all of them, and
 * lyric acquisition, parsing and rendering too.
 */

/*
 * Strict -std=c99 (the README's one-line build) hides the POSIX declarations
 * used here: PATH_MAX, getenv(), access().
 */
#define _POSIX_C_SOURCE 200809L

/*
 * The plugin compiles against DeaDBeeF's API 1.16 and declares the same floor in
 * the plugin struct the loader checks, so using newer API is a compile error.
 * 1.16 is the floor because streamer_get_playing_track_safe() (the only
 * race-free "current track" accessor, added in 1.16) is the newest call used
 * here; vis_spectrum_listen2() is 1.15. Never DDB_PLUGIN_SET_API_VERSION, which
 * would pin the build to the headers' own version.
 */
#define DDB_API_LEVEL 16

#include <deadbeef/deadbeef.h>

#include "feed.h"
#include "spectrum.h"

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/** Where lx-lyrics-app lives when it is not on $PATH. Written by tools/install.sh. */
#define LX_CONF_APP_PATH "lxlyrics.app_path"
/** Name reported in `hello.host`. */
#define LX_HOST_NAME "deadbeef"
/** The display app, resolved on $PATH when LX_CONF_APP_PATH is empty. */
#define LX_APP_NAME "lx-lyrics-app"
/** Metadata values are copied out of the playlist lock into buffers this big. */
#define LX_META_SIZE 1024

/*
 * Plugin-private message ids. DeaDBeeF reserves 1..28 and the 1000..1007
 * structured range. The feed thread uses this one to report the session's end
 * instead of touching the session itself: message() is dispatched on
 * DeaDBeeF's player thread, never on the feed thread.
 */
#define LX_EV_FEED_ENDED 0x4c590001u

static DB_functions_t* deadbeef;

/*
 * The running session: it starts with the player and ends with it, or earlier
 * when the app refuses the feed.
 *
 * It is started, stopped and fed on DeaDBeeF's player thread (upstream
 * src/main.c: player_mainloop() broadcasts `plugs[n]->message (msg, ctx, p1,
 * p2)`); the feed's reader thread only answers analyser requests, under
 * session_lock. A pointer read here is a borrow: session_feed_acquire() takes a
 * feed reference while the lock is held and the caller releases it (feed.h).
 */
static pthread_mutex_t session_lock = PTHREAD_MUTEX_INITIALIZER;
static lx_feed_t* session_feed;
static lx_spectrum_t* session_spectrum;

/* Borrows the session's feed: non-NULL only while a session runs, and alive
 * until the matching lx_feed_release(). */
static lx_feed_t* session_feed_acquire(void)
{
  pthread_mutex_lock(&session_lock);
  lx_feed_t* feed = lx_feed_acquire(session_feed);
  pthread_mutex_unlock(&session_lock);
  return feed;
}

static int64_t current_position_ms(void)
{
  return (int64_t)(deadbeef->streamer_get_playpos() * 1000.0f);
}

static ddb_playback_state_t current_state(void)
{
  DB_output_t* output = deadbeef->get_output();
  return output ? output->state() : DDB_PLAYBACK_STATE_STOPPED;
}

/* Copies a metadata value out of the playlist lock: pl_find_meta's pointer is
 * only valid while pl_lock() is held. */
static void copy_meta(DB_playItem_t* track, const char* key, char* value, size_t value_size)
{
  const char* meta = deadbeef->pl_find_meta(track, key);
  if (meta) {
    snprintf(value, value_size, "%s", meta);
  } else {
    value[0] = '\0';
  }
}

/* set_info for @p track: `path` is the local file the app reads lyrics from.
 * @p feed is borrowed by the caller. */
static void push_info(lx_feed_t* feed, DB_playItem_t* track)
{
  if (!feed || !track) {
    return;
  }
  char uri[PATH_MAX];
  char singer[LX_META_SIZE];
  char name[LX_META_SIZE];
  char album[LX_META_SIZE];
  deadbeef->pl_lock();
  copy_meta(track, ":URI", uri, sizeof(uri));
  copy_meta(track, "artist", singer, sizeof(singer));
  copy_meta(track, "title", name, sizeof(name));
  copy_meta(track, "album", album, sizeof(album));
  deadbeef->pl_unlock();

  const char* path = uri;
  if (strncmp(path, "file://", 7) == 0) {
    path += 7;
  }
  lx_feed_send_info(feed, path, singer, name, album, current_state() == DDB_PLAYBACK_STATE_PLAYING,
                    current_position_ms());
}

/* The app (re)starts the lyric timer from set_play, set_pause or set_stop.
 * @p feed is borrowed by the caller. */
static void push_state(lx_feed_t* feed)
{
  if (!feed) {
    return;
  }
  switch (current_state()) {
  case DDB_PLAYBACK_STATE_PLAYING:
    lx_feed_send_play(feed, current_position_ms());
    break;
  case DDB_PLAYBACK_STATE_PAUSED:
    lx_feed_send_pause(feed);
    break;
  default:
    lx_feed_send_stop(feed);
    break;
  }
}

static void on_analyser_data_requested(lx_feed_t* feed, void* userdata)
{
  (void)userdata;
  uint8_t frame[LX_FEED_SPECTRUM_BYTES];
  pthread_mutex_lock(&session_lock);
  lx_spectrum_t* spectrum = session_spectrum;
  bool ready = spectrum && lx_spectrum_read(spectrum, frame, sizeof(frame));
  pthread_mutex_unlock(&session_lock);
  if (ready) {
    lx_feed_send_spectrum(feed, frame, sizeof(frame));
  }
}

/* The app threw this feed out (protocol.md §7) or went away for good. The feed
 * has already closed the child's stdin; the session is over until the player
 * starts again, never respawned into the same error. */
static void on_protocol_error(lx_feed_t* feed, void* userdata, const char* reason)
{
  (void)feed;
  (void)userdata;
  deadbeef->log("lxlyrics: the app violated the protocol (%s)", reason ? reason : "unknown");
  deadbeef->sendmessage(LX_EV_FEED_ENDED, 0, 0, 0);
}

static void on_session_ended(lx_feed_t* feed, void* userdata)
{
  (void)feed;
  (void)userdata;
  deadbeef->sendmessage(LX_EV_FEED_ENDED, 0, 0, 0);
}

/* Runs on the feed thread every LX_FEED_STATUS_INTERVAL_MS: the periodic
 * set_status that keeps the app's line in sync while the track plays. */
static bool on_sample_status(lx_feed_t* feed, void* userdata, bool* is_play,
                             int64_t* played_time_ms)
{
  (void)feed;
  (void)userdata;
  if (current_state() != DDB_PLAYBACK_STATE_PLAYING) {
    return false;
  }
  *is_play = true;
  *played_time_ms = current_position_ms();
  return true;
}

/* Releases the running session, if any. lx_feed_stop() joins the reader thread
 * and drops the session's reference.
 *
 * @p host_alive is false only from lxlyrics_stop(): the player has already
 * destroyed its viz dispatcher by then, and vis_spectrum_unlisten() would
 * dispatch_sync() onto the dead queue and crash the player on every quit with a
 * live session (measured, see spectrum.h). */
static void stop_session(bool host_alive)
{
  pthread_mutex_lock(&session_lock);
  lx_feed_t* feed = session_feed;
  lx_spectrum_t* spectrum = session_spectrum;
  session_feed = NULL;
  session_spectrum = NULL;
  pthread_mutex_unlock(&session_lock);

  /* Unlisten before the child is torn down so no analyser frame can race the
   * feed's release; at player shutdown the registration is left to die with the
   * process instead (see above). */
  if (host_alive) {
    lx_spectrum_stop(spectrum);
  } else {
    lx_spectrum_forget(spectrum);
  }
  lx_feed_stop(feed);
}

/* Looks @p name up on $PATH. Returns false and writes "" when nothing
 * executable was found. */
static bool find_on_path(const char* name, char* path, size_t path_size)
{
  const char* search = getenv("PATH");
  if (!search) {
    return false;
  }
  const size_t name_size = strlen(name) + 1;
  for (const char* dir = search; *dir;) {
    const char* end = strchr(dir, ':');
    size_t dir_len = end ? (size_t)(end - dir) : strlen(dir);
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

/* $LX_CONF_APP_PATH when set, otherwise lx-lyrics-app on $PATH. */
static bool resolve_app_path(char* path, size_t path_size)
{
  deadbeef->conf_get_str(LX_CONF_APP_PATH, "", path, (int)path_size);
  if (path[0] != '\0') {
    return true;
  }
  return find_on_path(LX_APP_NAME, path, path_size);
}

/* Connects this player to the lyrics app. Player thread only. */
static void start_session(void)
{
  if (session_feed) {
    return;
  }
  char app_path[PATH_MAX];
  if (!resolve_app_path(app_path, sizeof(app_path))) {
    deadbeef->log("lxlyrics: %s not found; install it or set the \"%s\" config key", LX_APP_NAME,
                  LX_CONF_APP_PATH);
    return;
  }

  /* Subscribe before spawning: the app may ask for a frame as soon as it has
   * read the hello line, and hello.spectrum is only true when this succeeds. */
  lx_spectrum_t* spectrum = lx_spectrum_start(deadbeef);
  const lx_feed_callbacks_t callbacks = {
    .analyser_data_requested = on_analyser_data_requested,
    .close_requested = on_session_ended,
    .protocol_error = on_protocol_error,
    .child_exited = on_session_ended,
    .sample_status = on_sample_status,
  };
  lx_feed_t* feed = lx_feed_spawn(app_path, LX_HOST_NAME, spectrum != NULL, &callbacks, NULL);
  if (!feed) {
    lx_spectrum_stop(spectrum);
    deadbeef->log("lxlyrics: cannot spawn %s", app_path);
    return;
  }
  pthread_mutex_lock(&session_lock);
  session_spectrum = spectrum;
  session_feed = feed;
  pthread_mutex_unlock(&session_lock);
  deadbeef->log("lxlyrics: connected to the lyrics app (%s, spectrum %s)", app_path,
                spectrum ? "on" : "unavailable");

  /* What is already playing (protocol.md §3). */
  DB_playItem_t* track = deadbeef->streamer_get_playing_track_safe();
  if (track) {
    push_info(feed, track);
    deadbeef->pl_item_unref(track);
  }
  push_state(feed);
}

/* The player thread's playback mapping. The session's feed is borrowed once per
 * dispatch (session_feed_acquire() takes a reference under session_lock), so a
 * player shutting down meanwhile cannot free it. */
static void handle_playback_event(lx_feed_t* feed, uint32_t id, uintptr_t ctx, uint32_t p1)
{
  switch (id) {
  case DB_EV_SONGSTARTED: {
    ddb_event_track_t* event = (ddb_event_track_t*)ctx;
    push_info(feed, event ? event->track : NULL);
    push_state(feed);
    break;
  }
  case DB_EV_SONGCHANGED: {
    ddb_event_trackchange_t* event = (ddb_event_trackchange_t*)ctx;
    push_info(feed, event ? event->to : NULL);
    push_state(feed);
    break;
  }
  case DB_EV_TRACKINFOCHANGED: {
    /* Only the playing track matters here: this event fires for every edited
     * track. The ctx track is refcounted for the duration of the callback. */
    ddb_event_track_t* event = (ddb_event_track_t*)ctx;
    /* Must not run inside pl_lock(): the safe accessor takes the streamer lock. */
    DB_playItem_t* playing = deadbeef->streamer_get_playing_track_safe();
    if (playing) {
      if (event && event->track == playing) {
        push_info(feed, playing);
      }
      deadbeef->pl_item_unref(playing);
    }
    break;
  }
  case DB_EV_PAUSED:
    if (p1) {
      lx_feed_send_pause(feed);
    } else {
      lx_feed_send_play(feed, current_position_ms());
    }
    break;
  case DB_EV_STOP:
    lx_feed_send_stop(feed);
    break;
  case DB_EV_SEEKED: {
    ddb_event_playpos_t* event = (ddb_event_playpos_t*)ctx;
    if (event) {
      lx_feed_send_play(feed, (int64_t)(event->playpos * 1000.0f));
    }
    break;
  }
  default:
    break;
  }
}

static int lxlyrics_message(uint32_t id, uintptr_t ctx, uint32_t p1, uint32_t p2)
{
  (void)p2;
  switch (id) {
  case LX_EV_FEED_ENDED:
    if (session_feed) {
      deadbeef->log("lxlyrics: the lyrics app ended the session");
    }
    stop_session(true);
    return 0;
  case DB_EV_PLUGINSLOADED:
    /* The first message after every plugin is loaded and the streamer is up. */
    start_session();
    return 0;
  default:
    break;
  }

  lx_feed_t* feed = session_feed_acquire();
  if (!feed) {
    return 0;
  }
  handle_playback_event(feed, id, ctx, p1);
  lx_feed_release(feed);
  return 0;
}

static int lxlyrics_stop(void)
{
  stop_session(false);
  return 0;
}

static DB_misc_t lxlyrics_plugin = {
  DDB_REQUIRE_API_VERSION(1, 16).plugin.type = DB_PLUGIN_MISC,
  .plugin.version_major = 1,
  .plugin.version_minor = 0,
  .plugin.id = "lxlyrics",
  .plugin.name = "LX Lyrics",
  .plugin.descr = "Connects DeaDBeeF to the LX Lyrics app",
  .plugin.copyright = "Copyright (c) 2026 LX Lyrics contributors. GPL-3.0-only.",
  .plugin.stop = lxlyrics_stop,
  .plugin.message = lxlyrics_message,
};

/* The loader derives this symbol from the module basename: ddb_lxlyrics.so. */
DB_plugin_t* ddb_lxlyrics_load(DB_functions_t* api)
{
  deadbeef = api;
  return DB_PLUGIN(&lxlyrics_plugin);
}
