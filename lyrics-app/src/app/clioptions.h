/*
 * SPDX-License-Identifier: Apache-2.0
 * Portions derived from lx-music-desktop (https://github.com/lyswhut/lx-music-desktop),
 * Copyright (c) lyswhut, licensed under Apache-2.0.
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#pragma once

#include <string_view>

// Command-line contract defined in docs/protocol.md §3.
struct CliOptions {
  // --player-feed: spawned by a player's adapter. Carries that player's feed to
  // the running app (host/feedrelay.h) and opens no window.
  bool playerFeed = false;
  // --demo: standalone self-fed mode (fake track + synthetic spectrum), no host.
  bool demo = false;
  // --background: started by a player's relay, so without the settings dialog.
  bool background = false;
  // -session <id>: restarted by a desktop session manager at login.
  bool sessionRestored = false;
};

// Parses the command line before any QCoreApplication exists (the mode decides
// which one is created). Unknown arguments are ignored.
// Precedence: --player-feed > --demo > the app itself.
inline CliOptions parseCliOptions(int argc, char* const* argv)
{
  CliOptions options;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--player-feed") {
      options.playerFeed = true;
    } else if (arg == "--demo") {
      options.demo = true;
    } else if (arg == "--background") {
      options.background = true;
    } else if (arg == "-session" || arg == "--session") {
      options.sessionRestored = true;
    }
  }

  return options;
}
