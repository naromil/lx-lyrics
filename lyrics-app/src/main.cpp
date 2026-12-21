/*
 * SPDX-License-Identifier: Apache-2.0
 * Portions derived from lx-music-desktop (https://github.com/lyswhut/lx-music-desktop),
 * Copyright (c) lyswhut, licensed under Apache-2.0.
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#include <QApplication>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QIcon>
#include <QLocalSocket>
#include <QLockFile>
#include <QProcess>
#include <QSessionManager>
#include <QStandardPaths>
#include <QtGlobal>

#include <csignal>
#include <memory>

#include "app/appcontext.h"
#include "app/clioptions.h"
#include "app/globalhotkey.h"
#include "app/lyriccontroller.h"
#include "app/spectrumbridge.h"
#include "app/spectrumtransport.h"
#include "app/traymenu.h"
#include "host/feedrelay.h"
#include "host/feedsocket.h"
#include "host/orphansweep.h"
#include "host/parentwatch.h"
#include "host/pipeio.h"
#include "host/playerhub.h"
#include "i18n/translationmanager.h"
#include "window/lyricwindow.h"

namespace {

// Fake track for --demo: a multi-line lyric (active line = played color,
// inactive = unplay). Most lines are plain; one main line carries karaoke word
// tags, so it fills word by word while active, and one extended (tlrc) line
// keeps tags to prove the renderer strips them there. It flows
// through the SAME pipeline as a host set_info message
// (LyricController::setTrack -> LyricPlayer -> LyricRenderer), so the demo
// exercises the full render path.
TrackSnapshot makeDemoTrack()
{
  TrackSnapshot track;
  track.singer = QStringLiteral("Demo Singer");
  track.name = QStringLiteral("Demo Song");
  track.album = QStringLiteral("Demo Album");
  track.lrc = QStringLiteral("[00:00.00]Demo line one\n"
                             "[00:02.00]<0,1500>This <1500,1500>line has word tags\n"
                             "[00:05.00]Plain third line");
  track.tlrc = QStringLiteral("[00:00.00]First line translation\n"
                              "[00:02.00]<0,1200>醒目 <1200,800>金色\n"
                              "[00:05.00]Third line translation");
  track.rlrc = QStringLiteral("[00:00.00]First rōmaji\n"
                              "[00:02.00]Tagged rōmaji\n"
                              "[00:05.00]Third rōmaji");
  track.lxlrc = QString();
  track.isPlay = true;
  track.playedTimeMs = 0;
  return track;
}

// Starts the one app on behalf of a player. Detached, with its log in a file:
// the relay's stdout is the player's protocol pipe, and the app outlives both.
void startApp()
{
  const QString logDir = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) +
                         QStringLiteral("/lx-lyrics");
  QDir().mkpath(logDir);
  QProcess app;
  app.setProgram(QCoreApplication::applicationFilePath());
  app.setArguments({QStringLiteral("--background")});
  app.setStandardInputFile(QProcess::nullDevice());
  app.setStandardOutputFile(QProcess::nullDevice());
  app.setStandardErrorFile(logDir + QStringLiteral("/app.log"));
  if (!app.startDetached())
    qWarning() << "feed: cannot start the lyrics app:" << app.errorString();
}

// --player-feed: no window, just the wire between one player and the app.
int runRelay(int argc, char** argv)
{
  QCoreApplication app(argc, argv);

  // A player that died before closing our stdin leaves this relay with no EOF:
  // watch the parent too (host/parentwatch.h), then sweep the feeds of players
  // that died under an older build. The watch comes first, because the sweep
  // can block for up to a second per victim.
  ParentWatch parentWatch;
  QObject::connect(&parentWatch, &ParentWatch::orphaned, &app, [] {
    qWarning() << "feed: parent process is gone; exiting";
    QCoreApplication::quit();
  });
  parentWatch.start();
  reapOrphanFeeds();

  PipeReadDevice fromPlayer(0);
  PipeWriteDevice toPlayer(1);
  FeedRelay relay(&fromPlayer, &toPlayer, feedSocketPath());
  QObject::connect(&relay, &FeedRelay::appNeeded, &app, &startApp);
  QObject::connect(&relay, &FeedRelay::finished, &app, &QCoreApplication::exit,
                   Qt::QueuedConnection);
  relay.start();
  return QCoreApplication::exec();
}

// The app is already running and was opened again by hand: show its settings.
void raiseRunningApp()
{
  QLocalSocket socket;
  socket.connectToServer(feedSocketPath());
  if (!socket.waitForConnected(1000)) {
    qWarning() << "another LX Lyrics is starting or stuck:" << socket.errorString();
    return;
  }
  socket.write("{\"v\":2,\"action\":\"hello\",\"host\":\"launcher\"}\n"
               "{\"v\":2,\"action\":\"open_settings\"}\n");
  socket.waitForBytesWritten(1000);
  socket.disconnectFromServer();
}

} // namespace

int main(int argc, char* argv[])
{
  // Qt >= 6.11 drops qInfo/qWarning/qCritical output when stderr is not a
  // terminal, but this program's stderr is a log by design: a pipe or the
  // player's own log for a relay, a file for an app a relay started. Respect an
  // explicit override.
  if (!qEnvironmentVariableIsSet("QT_FORCE_STDERR_LOGGING"))
    qputenv("QT_FORCE_STDERR_LOGGING", QByteArrayLiteral("1"));

  // A bare ::write() to a pipe or socket with no reader raises SIGPIPE, whose
  // default action kills the process before the error can be handled.
  std::signal(SIGPIPE, SIG_IGN);

  const CliOptions cli = parseCliOptions(argc, argv);

  // Never come back on our own at login. Qt registers an app with the session
  // manager, which restarts it from its saved command line plus `-session <id>`.
  // The app opts out below; this ends an instance an older build's session
  // entry still brings back. A player starts the app when there is one to follow.
  if (cli.sessionRestored) {
    qWarning() << "started by session restore; exiting";
    return 0;
  }

  if (cli.playerFeed)
    return runRelay(argc, argv);

  // Force the X11 (xcb) platform: client-side window positioning (move()) is
  // only honored by X11; Wayland compositors ignore client-set positions,
  // breaking position restore. Respect an explicit user override; fall back
  // to the platform default otherwise.
  if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM"))
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("xcb"));

  QApplication app(argc, argv);
  QApplication::setApplicationDisplayName(QStringLiteral("LX Lyrics"));
  // Also the id the portal binds the global shortcut to.
  QGuiApplication::setDesktopFileName(QStringLiteral("io.github.naromil.LxLyrics"));
  QApplication::setWindowIcon(QIcon(QStringLiteral(":/icon.svg")));

#if QT_CONFIG(sessionmanager)
  const auto neverRestart = [](QSessionManager& manager) {
    manager.setRestartHint(QSessionManager::RestartNever);
  };
  QObject::connect(&app, &QGuiApplication::commitDataRequest, &app, neverRestart,
                   Qt::DirectConnection);
  QObject::connect(&app, &QGuiApplication::saveStateRequest, &app, neverRestart,
                   Qt::DirectConnection);
#endif

  // One app per user, whichever players are open. The lock settles two players
  // starting it at the same moment; the socket is what everyone talks to.
  QLockFile instanceLock(feedSocketPath() + QStringLiteral(".lock"));
  instanceLock.setStaleLockTime(0); // Stale only when its process is gone, never by age.
  if (!cli.demo && !instanceLock.tryLock(0)) {
    if (!cli.background)
      raiseRunningApp();
    return 0;
  }

  AppContext appContext(cli);
  appContext.config.load(); // Apply persisted settings before the window exists.

  // i18n after load() so a persisted common.langId is applied at startup;
  // subsequent changes are picked up through DesktopLyricConfig::settingChanged.
  appContext.i18n = std::make_unique<TranslationManager>(appContext.config, &appContext);

  // Outside the demo there is nothing to show until a player connects.
  auto* window = new LyricWindow(appContext.config, *appContext.i18n, /*hasPlayer=*/cli.demo);
  appContext.mainWindow = window;

  // Assemble the full lyric pipeline (task 2.13): LyricSelector -> LyricPlayer
  // -> LyricRenderer inside the window, live-synced to config. Shared by both
  // modes below (players and --demo self-feed).
  auto* lyricController = new LyricController(appContext, *window, &appContext);

  // Pause-faint watcher (port of usePauseHide.ts): the play boolean carried by
  // any state message decides whether the lyric window dims on pause. The
  // window is NEVER hidden or shown here — only content-faded via
  // LyricWindow::faint/unfaint (CSS-style opacity, not window opacity).
  appContext.pauseHide = std::make_unique<PauseHide>(appContext.config, &appContext);
  QObject::connect(appContext.pauseHide.get(), &PauseHide::faintRequested, window,
                   &LyricWindow::faint);
  QObject::connect(appContext.pauseHide.get(), &PauseHide::unfaintRequested, window,
                   &LyricWindow::unfaint);

  // Standalone self-feed (task 2.13): the fake track goes through the SAME
  // pipeline as a player's set_info. setTrack applies the snapshot's isPlay +
  // playedTime (makeDemoTrack plays from 0), which starts the player's own
  // clock and lets lineChanged move the renderer's active line. The visualizer
  // is fed by the synthetic transport, through the same bridge and gate.
  if (cli.demo) {
    // The X button fades the content out (inside LyricWindow), then quits.
    QObject::connect(window, &LyricWindow::closeAnimationFinished, &app, &QCoreApplication::quit);
    const TrackSnapshot demo = makeDemoTrack();
    lyricController->setTrack(demo);
    appContext.pauseHide->setPlayState(true); // The demo plays: keep it bright.
    window->setWindowTitle(QStringLiteral("DEMO: %1 - %2").arg(demo.name, demo.singer));
    appContext.spectrumTransport = std::make_unique<DemoSpectrumTransport>(&appContext);
    appContext.spectrumBridge = std::make_unique<SpectrumBridge>(
      window->spectrumWidget(), appContext.spectrumTransport.get(), appContext.config, &appContext);
    // The demo always displays: it must prove the render path even when the
    // config would hide the window.
    window->show();
    return QApplication::exec();
  }

  QApplication::setQuitOnLastWindowClosed(false); // Hidden is not gone: the tray stays.

  appContext.playerHub = std::make_unique<PlayerHub>();
  PlayerHub* hub = appContext.playerHub.get();
  if (!hub->listen(feedSocketPath()))
    return 1;

  // Every message of the followed player is routed into the music-state
  // machine: the lyric pipeline in LyricController, the play boolean into
  // PauseHide, the spectrum frames into SpectrumBridge.
  QObject::connect(hub, &PlayerHub::infoReceived, &appContext,
                   [&appContext, lyricController](const TrackSnapshot& info) {
                     lyricController->setTrack(info);
                     appContext.pauseHide->setPlayState(info.isPlay);
                   });
  QObject::connect(hub, &PlayerHub::lyricReceived, &appContext,
                   [lyricController](const LyricSnapshot& lyric) {
                     lyricController->setLyric(lyric);
                   });
  QObject::connect(hub, &PlayerHub::statusReceived, &appContext,
                   [&appContext, lyricController](const PlaybackSnapshot& status) {
                     lyricController->setStatus(status);
                     appContext.pauseHide->setPlayState(status.isPlay);
                   });
  QObject::connect(hub, &PlayerHub::offsetReceived, &appContext,
                   [lyricController](qint64 tempOffset) {
                     lyricController->setOffset(tempOffset);
                   });
  QObject::connect(hub, &PlayerHub::playbackRateReceived, &appContext,
                   [lyricController](double rate) {
                     lyricController->setPlaybackRate(rate);
                   });
  QObject::connect(hub, &PlayerHub::playReceived, &appContext,
                   [&appContext, lyricController](qint64 timeMs) {
                     lyricController->play(timeMs);
                     appContext.pauseHide->setPlayState(true);
                   });
  QObject::connect(hub, &PlayerHub::pauseReceived, &appContext, [&appContext, lyricController] {
    lyricController->pause();
    appContext.pauseHide->setPlayState(false);
  });
  QObject::connect(hub, &PlayerHub::stopReceived, &appContext, [&appContext, lyricController] {
    lyricController->stop();
    appContext.pauseHide->setPlayState(false);
  });
  QObject::connect(hub, &PlayerHub::openSettingsRequested, window,
                   &LyricWindow::openSettingsDialog);
  QObject::connect(hub, &PlayerHub::fullscreenReceived, window, &LyricWindow::setHostFullscreen);

  // Spectrum visualizer wiring: the bridge owns every spectrum-only coupling
  // (frames -> widget, requests -> player, the (playing && audioVisualization)
  // gate); requests reach only a player that declared an analyser.
  appContext.spectrumTransport = std::make_unique<FeedSpectrumTransport>(hub, &appContext);
  appContext.spectrumBridge = std::make_unique<SpectrumBridge>(
    window->spectrumWidget(), appContext.spectrumTransport.get(), appContext.config, &appContext);

  auto* tray = new TrayMenu(appContext.config, *appContext.i18n, &appContext);
  QObject::connect(tray, &TrayMenu::settingsRequested, window, &LyricWindow::openSettingsDialog);
  QObject::connect(tray, &TrayMenu::quitRequested, &app, [window] {
    window->hide();
    QCoreApplication::quit();
  });
  QObject::connect(hub, &PlayerHub::playerChanged, window, [hub, tray, window] {
    tray->setPlayer(hub->playerName());
    window->setHasPlayer(hub->hasPlayer());
  });

  // Show or hide is one switch, desktopLyric.enable: the X button, the
  // shortcut, the tray and the settings all flip it, and it is remembered.
  const auto setShown = [&appContext](bool on) {
    appContext.config.set(QStringLiteral("desktopLyric.enable"), on);
  };
  QObject::connect(window, &LyricWindow::closeInitiated, &appContext, [setShown] {
    setShown(false);
  });
  QObject::connect(window, &LyricWindow::closeAnimationFinished, &appContext, [setShown, window] {
    setShown(false);
    window->resetClose();
  });

  auto* hotkey = new GlobalHotkey(&appContext);
  QObject::connect(hotkey, &GlobalHotkey::triggerChanged, tray, &TrayMenu::setTrigger);
  QObject::connect(hotkey, &GlobalHotkey::pressed, &appContext, [&appContext, hub, setShown] {
    // With no player there is nothing on screen to flip; flipping the switch
    // anyway would leave the lyrics hidden at the next song for no visible reason.
    if (hub->hasPlayer())
      setShown(!appContext.config.isEnable());
  });
  hotkey->start();

  // Opened by hand: the settings are the visible answer. A player starts the
  // app with --background and only wants the lyrics.
  if (!cli.background)
    window->openSettingsDialog();

  const int exitCode = QApplication::exec();
  hub->close(); // Before the lock goes, so a new app cannot meet our socket.
  return exitCode;
}
