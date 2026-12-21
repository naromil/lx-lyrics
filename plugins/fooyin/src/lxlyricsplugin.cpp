/*
 * SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 LX Lyrics contributors.
 * This plugin drives the standalone lx-lyrics display; lyrics rendering logic
 * is ported from lx-music-desktop (Apache-2.0) and lives in the lyrics-app project.
 */

#include "lxlyricsplugin.h"

#include <core/engine/enginecontroller.h>
#include <core/player/playercontroller.h>
#include <utils/settings/settingsmanager.h>

#include <QDebug>
#include <QGuiApplication>
#include <QTimer>
#include <QWindow>

namespace {

// Where lx-lyrics-app lives when it is not on $PATH. Written by
// tools/install.sh; the app itself owns every setting a user would look for.
const QString kAppPathKey = QStringLiteral("LxLyrics/AppPath");

} // namespace

void LxLyricsPlugin::initialise(const Fooyin::CorePluginContext& context)
{
  m_playerController = context.playerController;
  m_settingsManager = context.settingsManager;
  m_engineController = context.engine;

  m_settingsManager->createSetting(kAppPathKey, QString());

  const bool spectrumAvailable = m_engineController && m_engineController->visualisationService();

  qInfo() << "[LX Lyrics] CorePlugin initialised; playerController, settingsManager, engine stored"
          << "| visualisationService:" << (spectrumAvailable ? "available" : "unavailable");
}

void LxLyricsPlugin::initialise(const Fooyin::GuiPluginContext& /*context*/)
{
  // Fullscreen watcher (protocol.md §5 set_fullscreen): the lyric app hides
  // behind Fooyin's MAIN window going fullscreen (reference
  // main_window_fullscreen event). The plugin lives INSIDE Fooyin's process,
  // so QGuiApplication::allWindows() reliably lists Fooyin's own windows.
  // EVERY window's windowStateChanged is observed, not just the focused
  // window's: a fullscreen window that leaves fullscreen while ANOTHER
  // window holds focus would otherwise never fire — the old focus-only
  // wiring missed that and the app stayed hidden until the next focus
  // change. Qt 6.11 has no QGuiApplication::windowAdded/windowRemoved, so
  // discovery is signal-driven: watchAllWindows() runs at startup, on every
  // focus move, and whenever any window's visibility changes; a destroyed
  // window re-checks whether the fullscreen window is gone (its
  // windowStateChanged connection auto-cleans via the context object).
  // Qt::UniqueConnection dedupes the repeated connects.
  //
  // Residual gap: a window created AND shown entirely between two scans is
  // never wired (its visibleChanged(true) fired before the connect), so if
  // it then enters fullscreen without taking focus, the lyric app stays
  // visible until the next re-scan trigger. No focus-based re-scan can
  // close this — an unwired window emits no focus signal by definition —
  // and practical impact is low: fullscreen is normally a focused-window
  // action (which re-scans first), and focusWindowChanged plus the forced
  // state send on app start self-heal.
  if (auto* guiApp = qobject_cast<QGuiApplication*>(QCoreApplication::instance())) {
    watchAllWindows(); // Seeds the tracked state before any app starts.
    // Belt-and-braces: a focus move re-scans (a new focused window gets
    // wired) and re-checks the current state.
    connect(guiApp, &QGuiApplication::focusWindowChanged, this, [this](QWindow*) {
      watchAllWindows();
    });
  }

  // One event-loop turn later, so that every plugin is initialised first.
  QTimer::singleShot(0, this, &LxLyricsPlugin::startSession);
}

void LxLyricsPlugin::shutdown()
{
  qInfo() << "[LX Lyrics] shutdown";

  // Closing the feed's stdin tells the app this player is gone. The session
  // objects go first so nothing is pushed into the teardown.
  teardownSession();
  if (m_feedWriter != nullptr) {
    m_feedWriter->stop();
  }
  m_feedWriter.reset();
}

void LxLyricsPlugin::startSession()
{
  if (m_feedWriter != nullptr || m_playerController == nullptr) {
    return;
  }
  m_feedWriter = std::make_unique<FeedWriter>();
  m_feedWriter->setAppPath(m_settingsManager->value(kAppPathKey).toString());
  // Declared in the hello line (protocol.md §5): the app only requests frames
  // when it is true.
  m_feedWriter->setSpectrumAvailable(m_engineController != nullptr &&
                                     m_engineController->visualisationService() != nullptr);

  // The settings manager lets the bridge drop the stop Fooyin issues while
  // quitting (Settings::Core::Shutdown), which would otherwise make the window
  // flicker "No lyrics" just before it goes.
  m_playerBridge =
    std::make_unique<PlayerBridge>(m_playerController, m_feedWriter.get(), m_settingsManager, this);
  m_spectrumSource = std::make_unique<SpectrumSource>(m_engineController, m_feedWriter.get(), this);
  connect(m_feedWriter.get(), &FeedWriter::analyserDataRequested, m_playerBridge.get(),
          &PlayerBridge::handleRequestAnalyserData);
  connect(m_playerBridge.get(), &PlayerBridge::analyserDataRequested, m_spectrumSource.get(),
          &SpectrumSource::onAnalyserDataRequested);

  connect(m_feedWriter.get(), &FeedWriter::appStarted, this, [this] {
    updateFullscreen(true); // Forced: the watcher only reports changes.
    m_playerBridge->onAppStarted();
  });
  // The app ended the session (a protocol error, §7, or it is gone for good).
  // It stays ended until Fooyin starts again: a respawn would loop on the same
  // error. Queued, because this is emitted from inside the writer.
  connect(
    m_feedWriter.get(), &FeedWriter::appExited, this,
    [this](int status) {
      qWarning() << "[LX Lyrics] the lyrics app ended the session, status" << status;
      teardownSession();
    },
    Qt::QueuedConnection);

  if (!m_feedWriter->spawn()) {
    qWarning() << "[LX Lyrics] cannot reach the lyrics app";
    teardownSession();
  }
}

void LxLyricsPlugin::teardownSession()
{
  if (m_playerBridge != nullptr) {
    m_playerBridge->stopPush();
  }
  // Spectrum source first: no analyser callbacks fire after teardown.
  m_spectrumSource.reset();
  m_playerBridge.reset();
}

void LxLyricsPlugin::watchAllWindows()
{
  const QList<QWindow*> windows = QGuiApplication::allWindows();
  for (QWindow* window : windows) {
    // UniqueConnection + this as the connection context: repeated connects
    // dedupe, and destroyed windows auto-clean their connections. The slots
    // are member functions, not lambdas: Qt::UniqueConnection with a functor
    // slot asserts in Debug builds (Qt 6.11 qobject.h).
    connect(window, &QWindow::windowStateChanged, this, &LxLyricsPlugin::onWindowStateChanged,
            Qt::UniqueConnection);
    connect(window, &QWindow::visibleChanged, this, &LxLyricsPlugin::onWindowVisibleChanged,
            Qt::UniqueConnection);
    connect(window, &QObject::destroyed, this, &LxLyricsPlugin::onWindowDestroyed,
            Qt::UniqueConnection);
  }
  updateFullscreen();
}

void LxLyricsPlugin::onWindowStateChanged()
{
  updateFullscreen();
}

void LxLyricsPlugin::onWindowVisibleChanged()
{
  watchAllWindows(); // A newly visible window may not have been wired yet.
}

void LxLyricsPlugin::onWindowDestroyed()
{
  updateFullscreen(); // The removed window may have been the fullscreen one.
}

void LxLyricsPlugin::updateFullscreen(bool force)
{
  // Fooyin's own windows (the plugin lives in its process): any window in
  // the fullscreen state counts — the lyric app must hide behind the main
  // window's fullscreen (protocol.md §5 set_fullscreen, reference
  // main_window_fullscreen event).
  bool isFullscreen = false;
  const QList<QWindow*> windows = QGuiApplication::allWindows();
  for (QWindow* window : windows) {
    // windowStates() carries the QFlags (QWindow::windowState() alone
    // returns a single Qt::WindowState in this Qt version).
    if (window->windowStates().testFlag(Qt::WindowFullScreen)) {
      isFullscreen = true;
      break;
    }
  }

  if (!force && m_lastFullscreenSent.has_value() && m_lastFullscreenSent.value() == isFullscreen) {
    return; // Unchanged state: nothing to report.
  }
  m_lastFullscreenSent = isFullscreen;
  if (m_feedWriter != nullptr) {
    m_feedWriter->sendSetFullscreen(isFullscreen);
  }
}
