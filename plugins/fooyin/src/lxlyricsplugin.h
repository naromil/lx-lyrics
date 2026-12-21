/*
 * SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 LX Lyrics contributors.
 * This plugin drives the standalone lx-lyrics display; lyrics rendering logic
 * is ported from lx-music-desktop (Apache-2.0) and lives in the lyrics-app project.
 */

#pragma once

#include "feedwriter.h"
#include "playerbridge.h"
#include "spectrumsource.h"

#include <core/plugins/coreplugin.h>
#include <core/plugins/plugin.h>
#include <gui/plugins/guiplugin.h>

#include <QObject>

#include <memory>
#include <optional>

namespace Fooyin {
class EngineController;
class PlayerController;
class SettingsManager;
} // namespace Fooyin

class LxLyricsPlugin : public QObject,
                       public Fooyin::Plugin,
                       public Fooyin::CorePlugin,
                       public Fooyin::GuiPlugin {
  Q_OBJECT
  Q_PLUGIN_METADATA(IID FOOYIN_PLUGIN_IID FILE "lxlyrics.json")
  Q_INTERFACES(Fooyin::Plugin Fooyin::CorePlugin Fooyin::GuiPlugin)

public:
  void initialise(const Fooyin::CorePluginContext& context) override;
  void initialise(const Fooyin::GuiPluginContext& context) override;
  void shutdown() override;

private:
  /// Connects Fooyin to the lyrics app: builds the session objects and spawns
  /// the feed child. Runs once, when the GUI is up.
  void startSession();
  /// Destroys PlayerBridge and SpectrumSource, so no playback push and no
  /// analyser callback can fire after the session ends. Idempotent.
  void teardownSession();
  /// Recomputes whether any Fooyin window is fullscreen and pushes it to the
  /// app as set_fullscreen (protocol.md §5) when the state changed, or
  /// whenever `force` is set (a freshly started child must receive the
  /// current state even if it has not changed).
  void updateFullscreen(bool force = false);
  /// Wires windowStateChanged on EVERY window in QGuiApplication::allWindows()
  /// (Qt::UniqueConnection + this as context: destroyed windows auto-clean,
  /// repeated connects dedupe), plus a visibleChanged re-scan hook and a
  /// destroyed re-check, then pushes the current fullscreen state. Called at
  /// startup and from focusWindowChanged; see GuiPlugin::initialise.
  void watchAllWindows();
  // The three slots below are connected from watchAllWindows() as
  // member-function pointers (not lambdas): Qt::UniqueConnection with a
  // functor slot asserts in Debug builds (Qt 6.11 qobject.h).
  /// QWindow::windowStateChanged slot: re-push the fullscreen state.
  void onWindowStateChanged();
  /// QWindow::visibleChanged slot: a newly visible window may not have been
  /// wired yet, so re-scan.
  void onWindowVisibleChanged();
  /// QObject::destroyed slot: the removed window may have been the fullscreen
  /// one, so re-check.
  void onWindowDestroyed();

  // Stored at initialise time; intentionally minimal.
  Fooyin::PlayerController* m_playerController = nullptr;
  Fooyin::SettingsManager* m_settingsManager = nullptr;
  Fooyin::EngineController* m_engineController = nullptr;

  // The feed child and its JSON lines.
  std::unique_ptr<FeedWriter> m_feedWriter;
  // Both live from startSession() to teardownSession().
  std::unique_ptr<PlayerBridge> m_playerBridge;
  std::unique_ptr<SpectrumSource> m_spectrumSource;

  // Fullscreen watcher (set_fullscreen): the last fullscreen state pushed to
  // the app; only a CHANGE is reported (except on app start, where the
  // current state is forced). The per-window observation lives in
  // watchAllWindows(), driven from GuiPlugin::initialise.
  std::optional<bool> m_lastFullscreenSent;
};
