/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 LX Lyrics contributors.
 */
// Integration tests for the lyric pipeline controller. Invalid timestamps
// ("[00:00.-1]..." from Skyland - Mich.lrc) now parse to STATIC lyric lines —
// rendered but never visited — and an all-static lyric is shown as a custom
// placeholder: the static text itself, centered like the no-lyrics
// placeholder, never active. Bare unsynced text (no timestamps at all) takes
// the same path. The empty-raw-text path pins the pre-existing metadata
// placeholder behavior, and a valid lyric proves real lines still bypass
// both placeholders. stop() clears the player, whose zero-line push must
// become the metadata placeholder, and toggling the metadata key while a
// zero-line lyric is current (empty or tag-only) must re-apply the
// placeholder live (it must NOT affect static lyrics).
//
// The user's real ~/.config/lx-lyrics/config.json is never touched:
// DesktopLyricConfig::~DesktopLyricConfig() flushes unconditionally, so the
// static init block below redirects the config dir to a per-process temp dir
// (same recipe as tst_config.cpp initTestCase).
#include <QApplication>
#include <QCheckBox>
#include <QCursor>
#include <QDir>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QGraphicsOpacityEffect>
#include <QGroupBox>
#include <QGuiApplication>
#include <QImage>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QRadioButton>
#include <QScreen>
#include <QShortcut>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTest>
#include <QToolButton>

#include <limits>

#include "app/appcontext.h"
#include "app/clioptions.h"
#include "app/lyriccontroller.h"
#include "app/spectrumbridge.h"
#include "app/spectrumtransport.h"
#include "bridge/pausehide.h"
#include "config/desktoplyricconfig.h"
#include "engine/lyricplayer.h"
#include "i18n/translationmanager.h"
#include "renderer/controlbar.h"
#include "renderer/lyricrenderer.h"
#include "renderer/spectrumwidget.h"
#include "settings/settingsdialog.h"
#include "testbootstrap.h"
#include "window/lyricwindow.h"

// Forces the offscreen platform for this widget suite (see testbootstrap.h):
// the window tests must run without a display server, like the renderer suite.
static const bool s_offscreenBootstrap = kForceOffscreen;

// Config isolation (never touch the developer's real tuned config): test mode
// redirects QStandardPaths::ConfigLocation under the temp dir, and
// XDG_CONFIG_HOME is overridden as a second safety net — exactly the recipe
// tst_config.cpp uses in initTestCase. Every DesktopLyricConfig in this suite
// flushes on destruction, so without this the tests would clobber
// ~/.config/lx-lyrics/config.json with defaults. (setTestModeEnabled affects
// QStandardPaths globally; that is the accepted pattern, see tst_config.)
static const bool s_configIsolation = [] {
  QStandardPaths::setTestModeEnabled(true);
  qputenv("XDG_CONFIG_HOME", (QDir::tempPath() + QStringLiteral("/lxlyrics-controller-test-") +
                              QString::number(QCoreApplication::applicationPid()))
                               .toUtf8());
  return true;
}();

class TestLyricWindow : public LyricWindow {
  Q_OBJECT
public:
  using LyricWindow::enterEvent; // Expose for choke-point testing.
  using LyricWindow::leaveEvent; // Expose for control-bar persistence testing.
  using LyricWindow::LyricWindow;
  using LyricWindow::pollHoverHide; // Expose for hover-poll testing.
};

// Minimal spectrum transport for the gate tests: answers every request with one
// fixed 128-byte frame and lets a test push the play boolean, so the bridge's
// (playing && audioVisualization) gate can be driven without a socket.
class TestSpectrumTransport : public SpectrumTransport {
public:
  explicit TestSpectrumTransport(QObject* parent = nullptr)
    : SpectrumTransport(parent)
  {
  }

  void requestFrame() override
  {
    ++m_requests;
    emit frameReceived(QByteArray(128, char(255)));
  }

  bool isPlaying() const override { return m_playing; }

  void setPlaying(bool playing)
  {
    m_playing = playing;
    emit playStateChanged(playing);
  }

  int requests() const { return m_requests; }

private:
  int m_requests = 0;
  bool m_playing = false;
};

namespace {

// Sends one left-button mouse event at a global position straight to a
// widget (the window's drag path or a resize handle), bypassing child hit
// testing; the offscreen platform has no native move/resize, so the manual
// drag/resize fallbacks run.
void sendLeftMouse(QWidget* target, QEvent::Type type, const QPoint& globalPos)
{
  const Qt::MouseButton button = type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton;
  const Qt::MouseButtons buttons =
    type == QEvent::MouseButtonRelease ? Qt::MouseButtons() : Qt::MouseButtons(Qt::LeftButton);
  QMouseEvent event(type, QPointF(target->mapFromGlobal(globalPos)), QPointF(globalPos), button,
                    buttons, Qt::NoModifier);
  QCoreApplication::sendEvent(target, &event);
}

QRect primaryAvailableGeometry()
{
  const QScreen* screen = QGuiApplication::primaryScreen();
  return screen != nullptr ? screen->availableGeometry() : QRect();
}

// The window's resize grip with the given cursor whose rect contains the
// given window-local point (the grips are private LyricWindow children).
QWidget* resizeHandleAt(LyricWindow& window, Qt::CursorShape shape, const QPoint& localPoint)
{
  const QList<QWidget*> children = window.findChildren<QWidget*>(Qt::FindDirectChildrenOnly);
  for (QWidget* child : children) {
    if (child->cursor().shape() == shape && child->geometry().contains(localPoint))
      return child;
  }
  return nullptr;
}

} // namespace

class TestLyricController : public QObject {
  Q_OBJECT

private slots:
  void invalidTimestampsRenderAsStaticLines();
  void unsyncedLyricShowsStaticTextPlaceholder();
  void emptyLyricShowsPlaceholder();
  void noLyricsPlaceholderFollowsLanguage();
  void validLyricShowsParsedLines();
  void karaokeLyricFillsWordByWord();
  void setTrackAppliesPlaybackSnapshot();
  void setLyricChangeWhilePlayingResumes();
  void identicalLyricRepushIsNoOp();
  void stopAfterValidLyricShowsPlaceholder();
  void metadataToggleReappliesPlaceholder();
  void mixedLyricNeverVisitsStaticLine();
  void setOffsetReplaceSemantics();
  void localOffsetNudgeStacksOnHostOffset();
  void localOffsetShortcutsAndToast();
  void settingsDialogLyricOffsetControls();
  void selectorToggleWhilePlayingKeepsRawPosition();
  void enableHideShowsWindow();
  void showTaskbarTogglesToolFlag();
  void fullscreenHideHidesWindow();
  void settingsDialogSurvivesWindowHide();
  void settingsDialogPlaybackCheckboxesDriveSelector();
  void settingsDialogAndGearFollowLanguage();
  void settingsDialogLanguageSelectorWritesLangId();
  void closeButtonRequestsClose();
  void storedPositionRescue_data();
  void storedPositionRescue();
  void lockScreenClampsWindowDrag();
  void lockScreenClampsResize();
  void enablingLockScreenClampsWindow();
  void unlockedControlBarStaysVisible();
  void playbackRateBoundaryRejectsInvalid();
  void animateCloseFadesThenSignals();
  void normalFaintDoesNotEmitCloseFinished();
  void closeDuringFaintStillFadesOut();
  void chokePointBlocksHoverFadeUpDuringClose();
  void animateCloseReentryIsNoOp();
  void closedWindowComesBackFullyDrawn();
  void hidesWithoutAPlayer();
  void pauseFaintSurvivesLockToggle();
  void pauseFaintSurvivesShowCycle();
  void pauseFaintSurvivesHoverPollWhileLocked();
  void pauseHideAutoFaintsAtStartup();
  void pauseHideStartupFaintCancelledByPlay();
  void pauseHideEnableMidSessionFaintsWhenPaused();
  void pauseHideEnableMidSessionStaysBrightWhenPlaying();
  void spectrumBackdropCoversWindowAndPaintsFrames();
  void spectrumRequestsStopWhileHidden();
  void spectrumGateFollowsPlayAndSetting();
};

void TestLyricController::invalidTimestampsRenderAsStaticLines()
{
  // Skyland - Mich.lrc regression: the '-' in "[00:00.-1]" is not in
  // kTimeFieldExp's [\d:.] class, so the text after it becomes a STATIC
  // lyric line (rendered, never visited). An all-static lyric is shown as a
  // CUSTOM placeholder: the static text itself, centered like the no-lyrics
  // placeholder, never active/colored. DELIBERATE DEVIATION from
  // line-player.js, which drops such lines (they used to fall through to
  // the metadata placeholder here).
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Skyland - Mich");
  snapshot.singer = QStringLiteral("Michal Wisniewski");
  snapshot.album = QStringLiteral("core");
  snapshot.lrc =
    QStringLiteral("[00:00.-1]作词: Michal Wisniewski\n[00:00.-1]作曲: Michal Wisniewski");
  controller.setTrack(snapshot);

  auto* renderer = window.contentContainer()->findChild<LyricRenderer*>();
  QVERIFY(renderer != nullptr);
  // The static text itself — NOT the 3-line metadata placeholder.
  QCOMPARE(renderer->lineCount(), 2);
  // Custom placeholder presentation: centered block, like the no-lyrics
  // placeholder.
  QVERIFY(renderer->centeredBlock());
  // Static lines are never visited: no played color, ever.
  QCOMPARE(renderer->colorProgressForLine(0), 0.0);
  QCOMPARE(renderer->colorProgressForLine(1), 0.0);
}

void TestLyricController::unsyncedLyricShowsStaticTextPlaceholder()
{
  // Regression: a fully timestamp-less lyric (UNSYNCEDLYRICS tags, text-only
  // .lrc sidecars) used to parse to ZERO lines and show "No lyrics" / the
  // metadata placeholder. Bare text now parses to STATIC lines, so the
  // unsynced text itself shows as the custom centered placeholder — like the
  // broken-timestamp case, rendered but never active/colored.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Skyland - Mich");
  snapshot.singer = QStringLiteral("Michal Wisniewski");
  snapshot.album = QStringLiteral("core");
  snapshot.lrc = QStringLiteral("作词: Michal Wisniewski\n作曲: Michal Wisniewski");
  controller.setTrack(snapshot);

  auto* renderer = window.contentContainer()->findChild<LyricRenderer*>();
  QVERIFY(renderer != nullptr);
  // The static text itself — NOT the 3-line metadata placeholder (this is
  // the regression: previously the zero-line parse showed the placeholder).
  QCOMPARE(renderer->lineCount(), 2);
  // Custom placeholder presentation: centered block, like the no-lyrics
  // placeholder.
  QVERIFY(renderer->centeredBlock());
  // Static lines are never visited: no played color, ever, and no active
  // line index is ever reported.
  QCOMPARE(renderer->colorProgressForLine(0), 0.0);
  QCOMPARE(renderer->colorProgressForLine(1), 0.0);
  QCOMPARE(renderer->activeLine(), -1);
}

void TestLyricController::emptyLyricShowsPlaceholder()
{
  // The pre-existing no-lyrics path: an empty raw lyric shows the track
  // placeholder (name/singer/album) instead of a blank pane.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Skyland - Mich");
  snapshot.singer = QStringLiteral("Michal Wisniewski");
  snapshot.album = QStringLiteral("core");
  // lrc stays empty: no lyric at all.
  controller.setTrack(snapshot);

  auto* renderer = window.contentContainer()->findChild<LyricRenderer*>();
  QVERIFY(renderer != nullptr);
  QCOMPARE(renderer->lineCount(), 3);
}

void TestLyricController::noLyricsPlaceholderFollowsLanguage()
{
  // The plain "No lyrics" placeholder is the app-local lxlyrics__no_lyrics
  // key, not an English literal: it is painted in the active pack and a live
  // common.langId switch repaints it. Real lyric lines are never touched.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("en-us")));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  auto* renderer = window.contentContainer()->findChild<LyricRenderer*>();
  QVERIFY(renderer != nullptr);

  // A track with no metadata and no lyric: the single placeholder line.
  controller.setTrack(TrackSnapshot{});
  QCOMPARE(renderer->lineCount(), 1);
  QCOMPARE(renderer->lineText(0), QStringLiteral("No lyrics"));

  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("zh-cn")));
  QCOMPARE(renderer->lineCount(), 1);
  QCOMPARE(renderer->lineText(0), QStringLiteral("暂无歌词"));

  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("zh-tw")));
  QCOMPARE(renderer->lineText(0), QStringLiteral("暫無歌詞"));

  // Metadata toggle off with a titled track: the plain placeholder, still
  // translated.
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.isShowNoLyricMetadata"), false));
  TrackSnapshot titled;
  titled.name = QStringLiteral("Skyland - Mich");
  controller.setTrack(titled);
  QCOMPARE(renderer->lineCount(), 1);
  QCOMPARE(renderer->lineText(0), QStringLiteral("暫無歌詞"));

  // Once real lyrics arrive, a language switch leaves them alone.
  titled.lrc = QStringLiteral("[00:01.00]Hello\n[00:02.00]World");
  controller.setTrack(titled);
  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("en-us")));
  QCOMPARE(renderer->lineCount(), 2);
  QCOMPARE(renderer->lineText(0), QStringLiteral("Hello"));
}

void TestLyricController::validLyricShowsParsedLines()
{
  // Real lyrics still bypass the placeholder: the two parsed timed lines
  // are pushed to the renderer as-is.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Skyland - Mich");
  snapshot.singer = QStringLiteral("Michal Wisniewski");
  snapshot.album = QStringLiteral("core");
  snapshot.lrc = QStringLiteral("[00:01.00]Hello\n[00:02.00]World");
  controller.setTrack(snapshot);

  auto* renderer = window.contentContainer()->findChild<LyricRenderer*>();
  QVERIFY(renderer != nullptr);
  QCOMPARE(renderer->lineCount(), 2);
}

void TestLyricController::karaokeLyricFillsWordByWord()
{
  // An lxlrc (karaoke) lyric reaches the renderer with its parsed words and
  // line times, and the fill follows the player's clock: the line before the
  // active one is finished, the active one is mid-fill, the next untouched.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Karaoke");
  snapshot.lrc = QStringLiteral("[00:00.00]ab cd\n[00:02.00]ef gh\n[00:30.00]ij");
  snapshot.lxlrc = QStringLiteral("[00:00.00]<0,1000>ab<1000,1000> cd\n"
                                  "[00:02.00]<0,1000>ef<1000,1000> gh\n"
                                  "[00:30.00]<0,1000>ij");
  snapshot.isPlay = true;
  snapshot.playedTimeMs = 3000; // halfway through " gh" of line 1
  controller.setTrack(snapshot);

  auto* renderer = window.contentContainer()->findChild<LyricRenderer*>();
  QVERIFY(renderer != nullptr);
  QCOMPARE(renderer->lineCount(), 3);
  QCOMPARE(controller.player()->currentLine(), 1);
  QCOMPARE(renderer->activeLine(), 1);
  QCOMPARE(renderer->filledGlyphsForLine(0), 4.0);
  const double active = renderer->filledGlyphsForLine(1);
  QVERIFY2(active >= 2.0 && active < 4.0, qPrintable(QString::number(active)));
  QCOMPARE(renderer->filledGlyphsForLine(2), 0.0);

  // Pausing freezes the fill while the lyric clock keeps running.
  controller.pause();
  const double frozen = renderer->filledGlyphsForLine(1);
  QTest::qWait(200);
  QCOMPARE(renderer->filledGlyphsForLine(1), frozen);
}

void TestLyricController::setTrackAppliesPlaybackSnapshot()
{
  // REGRESSION: set_info is a FULL snapshot, but setTrack applied only the
  // metadata and the lyric; isPlay/played_time waited for the next
  // set_status. A lone set_info must start (or pause) the clock on the
  // snapshot's position.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Snapshot");
  snapshot.singer = QStringLiteral("Singer");
  snapshot.lrc = QStringLiteral("[00:01.00]A\n[00:02.00]B\n[00:10.00]C");
  snapshot.isPlay = true;
  snapshot.playedTimeMs = 2000;
  controller.setTrack(snapshot);

  // The snapshot's played_time lands the clock on line 1 (2000 ms + the
  // 60 ms line-mode lead-in), not on line 0 as a 0 ms start would.
  QVERIFY(controller.player()->isPlaying());
  QCOMPARE(controller.player()->currentLine(), 1);
  QCOMPARE(controller.player()->currentText(), QStringLiteral("B"));

  // The same track with a paused snapshot pauses the clock.
  snapshot.isPlay = false;
  controller.setTrack(snapshot);
  QVERIFY(!controller.player()->isPlaying());
}

void TestLyricController::setLyricChangeWhilePlayingResumes()
{
  // REGRESSION: LyricPlayer::setLyric pauses a playing clock while it
  // re-parses, and setLyric discarded the changed flag, so a host lyric edit
  // (set_lyric, protocol §5) froze the lyric window. A REAL change while
  // playing must re-anchor on the RAW position captured BEFORE the pause.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Edit");
  snapshot.singer = QStringLiteral("Singer");
  snapshot.lrc = QStringLiteral("[00:01.00]A\n[00:05.00]B\n[00:10.00]C");
  controller.setTrack(snapshot);

  controller.play(2000);
  QVERIFY(controller.player()->isPlaying());
  QCOMPARE(controller.player()->currentText(), QStringLiteral("A"));

  LyricSnapshot lyric;
  lyric.lrc = QStringLiteral("[00:01.00]A2\n[00:05.00]B\n[00:10.00]C");
  controller.setLyric(lyric);

  QVERIFY(controller.player()->isPlaying()); // Resumed after the re-parse pause.
  QCOMPARE(controller.player()->currentText(), QStringLiteral("A2"));
  // Same moment: raw ~2000 ms + the 60 ms line-mode lead-in once. Replaying
  // the offset-inclusive clock would add the lead-in a second time.
  QVERIFY(qAbs(controller.player()->currentPositionMs() - 2060) < 100);
}

void TestLyricController::identicalLyricRepushIsNoOp()
{
  // The host re-pushes set_lyric periodically. An identical re-push is
  // deduped by the player and must stay a no-op: no pause, no re-anchor.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Repeat");
  snapshot.singer = QStringLiteral("Singer");
  snapshot.lrc = QStringLiteral("[00:01.00]A\n[00:05.00]B\n[00:10.00]C");
  controller.setTrack(snapshot);
  controller.play(2000);
  QVERIFY(controller.player()->isPlaying());

  const qint64 before = controller.player()->currentPositionMs();
  LyricSnapshot same;
  same.lrc = snapshot.lrc;
  controller.setLyric(same);

  QVERIFY(controller.player()->isPlaying());
  QCOMPARE(controller.player()->currentText(), QStringLiteral("A"));
  // The clock keeps running: it did not jump back to the raw ~2000 ms a
  // replayed play(raw) would anchor (before already includes the 60 ms
  // line-mode lead-in).
  QVERIFY(controller.player()->currentPositionMs() >= before);
}

void TestLyricController::stopAfterValidLyricShowsPlaceholder()
{
  // stop() clears the player's lines; the resulting zero-line
  // lyricsChanged push must show the no-lyrics placeholder (name/singer/
  // album), never a blank pane.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Skyland - Mich");
  snapshot.singer = QStringLiteral("Michal Wisniewski");
  snapshot.album = QStringLiteral("core");
  snapshot.lrc = QStringLiteral("[00:01.00]Hello\n[00:02.00]World");
  controller.setTrack(snapshot);

  auto* renderer = window.contentContainer()->findChild<LyricRenderer*>();
  QVERIFY(renderer != nullptr);
  QCOMPARE(renderer->lineCount(), 2);

  controller.stop();
  // The placeholder (name/singer/album) replaces the cleared lyric lines.
  QCOMPARE(renderer->lineCount(), 3);
}

void TestLyricController::metadataToggleReappliesPlaceholder()
{
  // Toggling desktopLyric.isShowNoLyricMetadata while a TAG-ONLY lyric
  // ([ti:Title]) is current must re-apply the placeholder live: the lyric
  // parses to ZERO lines while its raw text is non-empty, so the toggle
  // drives reapplyLyricSelection, whose setLyric dedups (no lyricsChanged)
  // and whose lines().isEmpty() guard re-shows the placeholder with the new
  // metadata setting. The tag-only fixture discriminates the current
  // lines().isEmpty() guard from the old hasLyrics() guard (which would
  // skip the re-apply and leave the placeholder unchanged). The toggle must
  // NOT affect static lyrics (they are real text, not the metadata
  // placeholder), so the invalid-timestamp fixture no longer applies here.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Skyland - Mich");
  snapshot.singer = QStringLiteral("Michal Wisniewski");
  snapshot.album = QStringLiteral("core");
  // lrc = "[ti:Title]": a tag-only lyric that parses to zero lines while
  // the raw text is non-empty, so the metadata placeholder shows.
  snapshot.lrc = QStringLiteral("[ti:Title]");
  controller.setTrack(snapshot);

  auto* renderer = window.contentContainer()->findChild<LyricRenderer*>();
  QVERIFY(renderer != nullptr);
  QCOMPARE(renderer->lineCount(), 3);

  // The public config setter emits settingChanged synchronously, which is
  // the exact production path the controller's private onSettingChanged slot
  // is wired to — no meta-object invocation needed.
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.isShowNoLyricMetadata"), false));

  // Metadata off: the placeholder collapses to the plain "No lyrics" line.
  QCOMPARE(renderer->lineCount(), 1);
}

void TestLyricController::mixedLyricNeverVisitsStaticLine()
{
  // A static lead line precedes the timed lines: it must never become the
  // active line or take the played color, and a mixed lyric must not flip
  // to the centered placeholder. All assertions run on state reached
  // synchronously by play() — no event-loop spinning needed.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Skyland - Mich");
  snapshot.singer = QStringLiteral("Michal Wisniewski");
  snapshot.album = QStringLiteral("core");
  snapshot.lrc = QStringLiteral("[00:00.-1]作词: X\n[00:01.00]Hello\n[00:02.00]World");
  controller.setTrack(snapshot);

  auto* renderer = window.contentContainer()->findChild<LyricRenderer*>();
  QVERIFY(renderer != nullptr);
  QCOMPARE(renderer->lineCount(), 3);
  QVERIFY(!renderer->centeredBlock()); // Mixed lyric: normal scroll layout.

  // Pre-play the player parks on the static lead line (index 0) and reports
  // -1, so the renderer must have no active line — a static line would be
  // active as 0 only if BOTH the currentLine() guard and the renderer clamp
  // were reverted.
  QCOMPARE(renderer->activeLine(), -1);

  controller.play(1500); // Line 1 ("Hello", 1000ms) becomes active.

  // lineChanged -> setActiveLine is direct/synchronous, so the timed
  // "Hello" line is active right away.
  QCOMPARE(renderer->activeLine(), 1);

  // The static line 0 precedes the active line 1 and must stay unplayed —
  // never colored, even though play() advanced past its (nonexistent) time.
  QCOMPARE(renderer->colorProgressForLine(0), 0.0);
}

void TestLyricController::setOffsetReplaceSemantics()
{
  // Protocol §5 + reference setLyricOffset (renderer/core/lyric.ts): the
  // host sends the ABSOLUTE user-part offset (total user offset minus the
  // lyric's own [offset:] tag) and REPLACES on every message. Accumulating
  // would double-apply on an adjustment change or reconnect resend (1000 +
  // 1500 = 2500). The tagged lyric keeps m_lineMode false and carries no
  // [offset:] tag, so player->offset() equals the user part exactly.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Test");
  snapshot.singer = QStringLiteral("Singer");
  snapshot.lrc = QStringLiteral("[00:01.00]<0,999>Hello\n[00:02.00]World");
  controller.setTrack(snapshot);

  controller.setOffset(1000);
  QCOMPARE(controller.player()->offset(), qint64(1000));

  // A second message (adjustment change / reconnect resend) REPLACES.
  controller.setOffset(1500);
  QCOMPARE(controller.player()->offset(), qint64(1500)); // NOT 2500.
}

void TestLyricController::localOffsetNudgeStacksOnHostOffset()
{
  // The keyboard nudge is ADDED to the host's set_offset value: a later
  // set_offset replaces only the host part, a re-pushed snapshot of the same
  // track keeps the nudge, and a different track resets it (per-track,
  // session-only — nothing is written to the config).
  AppContext ctx(CliOptions{});
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);
  QSignalSpy changedSpy(&controller, &LyricController::localOffsetChanged);

  TrackSnapshot track;
  track.name = QStringLiteral("Test");
  track.path = QStringLiteral("/music/a.flac");
  track.lrc = QStringLiteral("[00:01.00]<0,999>A\n[00:02.00]B\n[00:03.00]C");
  controller.setTrack(track);
  controller.setOffset(1000);

  controller.adjustLocalOffset(500);
  QCOMPARE(controller.localOffsetMs(), qint64(500));
  QCOMPARE(controller.player()->offset(), qint64(1500));
  QCOMPARE(changedSpy.count(), 1);
  QCOMPARE(changedSpy.at(0).at(0).value<qint64>(), qint64(500));

  // Host adjustment change: replaces the host part, the nudge stays on top.
  controller.setOffset(2000);
  QCOMPARE(controller.player()->offset(), qint64(2500));

  // The same track re-pushed (set_info is a full snapshot) keeps the nudge.
  controller.setTrack(track);
  QCOMPARE(controller.localOffsetMs(), qint64(500));
  QCOMPARE(controller.player()->offset(), qint64(2500));

  // A different track starts from the host offset alone, silently.
  TrackSnapshot next = track;
  next.path = QStringLiteral("/music/b.flac");
  controller.setTrack(next);
  QCOMPARE(controller.localOffsetMs(), qint64(0));
  QCOMPARE(controller.player()->offset(), qint64(2000));
  QCOMPARE(changedSpy.count(), 1);

  // Pathless tracks (streams) are told apart by their metadata.
  TrackSnapshot stream;
  stream.name = QStringLiteral("Stream one");
  stream.lrc = track.lrc;
  controller.setTrack(stream);
  controller.adjustLocalOffset(-500);
  controller.setTrack(stream);
  QCOMPARE(controller.localOffsetMs(), qint64(-500));
  stream.name = QStringLiteral("Stream two");
  controller.setTrack(stream);
  QCOMPARE(controller.localOffsetMs(), qint64(0));

  // While playing the nudge re-anchors the clock: 1.6 s + 0.5 s lands on B.
  controller.setOffset(0);
  controller.play(1600);
  QCOMPARE(controller.player()->currentLine(), 0);
  controller.adjustLocalOffset(500);
  QCOMPARE(controller.player()->currentLine(), 1);
  controller.resetLocalOffset();
  QCOMPARE(controller.localOffsetMs(), qint64(0));
  QCOMPARE(controller.player()->offset(), qint64(0));
  controller.pause();
}

void TestLyricController::localOffsetShortcutsAndToast()
{
  // Ctrl+Up / Ctrl+Down / Ctrl+0 are window shortcuts (ApplicationShortcut,
  // so a locked window keeps them) that drive the controller's nudge, and
  // every press is answered with a translated toast of the new value.
  AppContext ctx(CliOptions{});
  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("en-us")));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  const auto activate = [&window](const QKeySequence& keys) {
    const QList<QShortcut*> shortcuts = window.findChildren<QShortcut*>();
    for (QShortcut* shortcut : shortcuts) {
      if (shortcut->key() == keys) {
        QCOMPARE(shortcut->context(), Qt::ApplicationShortcut);
        emit shortcut->activated();
        return;
      }
    }
    QFAIL(qPrintable(QStringLiteral("no shortcut for ") + keys.toString()));
  };

  activate(QKeySequence(Qt::ControlModifier | Qt::Key_Up));
  QCOMPARE(controller.localOffsetMs(), LyricWindow::kLyricOffsetStepMs);
  QCOMPARE(window.lastLyricOffsetToast(), QStringLiteral("Lyric offset: +0.5 s"));

  activate(QKeySequence(Qt::ControlModifier | Qt::Key_Up));
  QCOMPARE(window.lastLyricOffsetToast(), QStringLiteral("Lyric offset: +1 s"));

  activate(QKeySequence(Qt::ControlModifier | Qt::Key_Down));
  activate(QKeySequence(Qt::ControlModifier | Qt::Key_Down));
  activate(QKeySequence(Qt::ControlModifier | Qt::Key_Down));
  QCOMPARE(controller.localOffsetMs(), -LyricWindow::kLyricOffsetStepMs);
  QCOMPARE(window.lastLyricOffsetToast(), QStringLiteral("Lyric offset: -0.5 s"));

  activate(QKeySequence(Qt::ControlModifier | Qt::Key_0));
  QCOMPARE(controller.localOffsetMs(), qint64(0));
  QCOMPARE(window.lastLyricOffsetToast(), QStringLiteral("Lyric offset: 0 s"));

  // The toast follows the UI language.
  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("zh-cn")));
  activate(QKeySequence(Qt::ControlModifier | Qt::Key_Up));
  QCOMPARE(window.lastLyricOffsetToast(), QStringLiteral("歌词偏移：+0.5 秒"));
}

void TestLyricController::settingsDialogLyricOffsetControls()
{
  // The settings dialog's -/+/reset buttons are a visible path to the same
  // local nudge as Ctrl+Down / Ctrl+Up / Ctrl+0, and its label shows the live
  // value — including changes made by the shortcuts, the silent per-track
  // reset, and across a language rebuild of the widget tree.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("en-us")));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot first;
  first.path = QStringLiteral("/music/first.flac");
  first.lrc = QStringLiteral("[00:01.00]A\n[00:03.00]B");
  controller.setTrack(first);

  // A nudge made before the dialog exists is shown when it first opens.
  controller.adjustLocalOffset(LyricWindow::kLyricOffsetStepMs);

  window.openSettingsDialog();
  auto* dialog = window.findChild<SettingsDialog*>();
  if (dialog == nullptr)
    QFAIL("the settings dialog was not created");

  const auto label = [dialog] {
    const auto* widget = dialog->findChild<QLabel*>(QStringLiteral("lxlyrics.lyricOffset"));
    return widget != nullptr ? widget->text() : QStringLiteral("<missing label>");
  };
  const auto button = [dialog](const QString& name) {
    return dialog->findChild<QPushButton*>(QStringLiteral("lxlyrics.lyricOffset.") + name);
  };
  QPushButton* later = button(QStringLiteral("later"));
  QPushButton* earlier = button(QStringLiteral("earlier"));
  QPushButton* reset = button(QStringLiteral("reset"));
  if (later == nullptr || earlier == nullptr || reset == nullptr)
    QFAIL("a lyric-offset button is missing from the settings dialog");

  QCOMPARE(label(), QStringLiteral("Lyric offset: +0.5 s"));
  QCOMPARE(earlier->text(), QStringLiteral("+0.5 s"));
  QCOMPARE(later->text(), QStringLiteral("\u22120.5 s"));
  QVERIFY(earlier->toolTip().contains(QStringLiteral("Ctrl+Up")));
  QVERIFY(later->toolTip().contains(QStringLiteral("Ctrl+Down")));
  QVERIFY(reset->toolTip().contains(QStringLiteral("Ctrl+0")));

  earlier->click();
  QCOMPARE(controller.localOffsetMs(), 2 * LyricWindow::kLyricOffsetStepMs);
  QCOMPARE(label(), QStringLiteral("Lyric offset: +1 s"));
  // A click gets the same toast as the shortcut.
  QCOMPARE(window.lastLyricOffsetToast(), QStringLiteral("Lyric offset: +1 s"));

  later->click();
  later->click();
  later->click();
  QCOMPARE(controller.localOffsetMs(), -LyricWindow::kLyricOffsetStepMs);
  QCOMPARE(label(), QStringLiteral("Lyric offset: -0.5 s"));

  reset->click();
  QCOMPARE(controller.localOffsetMs(), qint64(0));
  QCOMPARE(label(), QStringLiteral("Lyric offset: 0 s"));

  // Keyboard nudges (the same controller entry point) keep the label live.
  controller.adjustLocalOffset(LyricWindow::kLyricOffsetStepMs);
  QCOMPARE(label(), QStringLiteral("Lyric offset: +0.5 s"));

  // A language switch rebuilds the dialog; the value survives the rebuild.
  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("zh-cn")));
  QCOMPARE(label(), QStringLiteral("歌词偏移：+0.5 秒"));
  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("en-us")));

  // A different track silently drops the nudge (no toast); the label follows.
  const QString toastBefore = window.lastLyricOffsetToast();
  TrackSnapshot second;
  second.path = QStringLiteral("/music/second.flac");
  second.lrc = first.lrc;
  controller.setTrack(second);
  QCOMPARE(controller.localOffsetMs(), qint64(0));
  QCOMPARE(label(), QStringLiteral("Lyric offset: 0 s"));
  QCOMPARE(window.lastLyricOffsetToast(), toastBefore);
}

void TestLyricController::selectorToggleWhilePlayingKeepsRawPosition()
{
  // REGRESSION (double-offset, selector re-selection): toggling a lyric
  // selector key (player.isPlayLxlrc / translation / roma) while playing
  // re-selects the lyric, and the new selection can carry a DIFFERENT
  // [offset:] tag and line mode — so the total offset changes. The
  // controller used to capture the offset-INCLUSIVE clock position and
  // re-anchor through play(), applying the OLD total offset a second time on
  // top of the NEW one: the lyric jumped by the tag/user offset. The raw
  // caller position must cross the re-anchor instead, so the new total
  // offset applies exactly once.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  // lxlrc (default selection: karaoke, no tag, no line mode) vs plain lrc
  // (line mode + [offset:500]) — switching between them changes the total
  // offset from 1000 to 1560 with a 1000 ms user offset.
  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Selector");
  snapshot.singer = QStringLiteral("Singer");
  snapshot.lrc = QStringLiteral("[offset:500]\n[00:01.00]A\n[00:03.00]B\n[00:05.00]C");
  snapshot.lxlrc = QStringLiteral("[00:01.00]<0,500>A\n[00:03.00]<0,500>B\n[00:05.00]<0,500>C");
  controller.setTrack(snapshot);

  controller.setOffset(1000);
  controller.play(2000); // lxlrc selected: total 1000, clock 3000, line 1 "B".

  QCOMPARE(controller.player()->offset(), qint64(1000));
  QVERIFY(controller.player()->isPlaying());
  QCOMPARE(controller.player()->currentLine(), 1);

  // Toggle isPlayLxlrc off: the plain lrc is selected — total offset becomes
  // 500 (tag) + 1000 (user) + 60 (line mode) = 1560. The clock must
  // re-anchor to raw (~2000) + 1560 = ~3560 — still inside line 1's span —
  // with NO extra jump from the old offset (the buggy path re-anchored the
  // old clock ~3000 + 1560 = ~4560, a 1000 ms jump).
  QVERIFY(ctx.config.set(QStringLiteral("player.isPlayLxlrc"), false));

  QCOMPARE(controller.player()->offset(), qint64(1560));
  QVERIFY(controller.player()->isPlaying());
  QCOMPARE(controller.player()->currentLine(), 1);
  QCOMPARE(controller.player()->currentText(), QStringLiteral("B"));
  QVERIFY(qAbs(controller.player()->currentPositionMs() - 3560) < 100);
}

void TestLyricController::enableHideShowsWindow()
{
  // The "Enable desktop lyric" checkbox (desktopLyric.enable) now has a
  // consumer: off hides the window, on shows it again — the standalone
  // analog of the reference closeWindow()/createWindow() (winLyric/index.ts).
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  // The ctor applies the host conditions once: with enable=true (default)
  // the window is already shown by the fixture.
  QVERIFY(window.isVisible());

  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.enable"), false));
  QVERIFY(!window.isVisible());

  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.enable"), true));
  QVERIFY(window.isVisible());
}

void TestLyricController::showTaskbarTogglesToolFlag()
{
  // REGRESSION: applySetting re-applied Qt::Tool when isShowTaskbar was TRUE
  // — the exact opposite of the constructor (Qt::Tool when the setting is
  // OFF). Qt::Tool windows have no taskbar entry, so the live toggle hid the
  // entry it had just been asked to show.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  QCOMPARE(ctx.config.isShowTaskbar(), false);
  QVERIFY(window.windowFlags().testFlag(Qt::Tool));

  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.isShowTaskbar"), true));
  QVERIFY(!window.windowFlags().testFlag(Qt::Tool));

  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.isShowTaskbar"), false));
  QVERIFY(window.windowFlags().testFlag(Qt::Tool));
}

void TestLyricController::fullscreenHideHidesWindow()
{
  // Protocol set_fullscreen (host main-window fullscreen) + desktopLyric.
  // fullscreenHide: hidden while the host is fullscreen, shown again when it
  // leaves; without fullscreenHide the fullscreen state must not touch the
  // window (reference main_window_fullscreen event).
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);
  QVERIFY(window.isVisible());

  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.fullscreenHide"), true));
  window.setHostFullscreen(true);
  QVERIFY(!window.isVisible());

  window.setHostFullscreen(false);
  QVERIFY(window.isVisible());

  // fullscreenHide off: fullscreen must leave the window visible.
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.fullscreenHide"), false));
  window.setHostFullscreen(true);
  QVERIFY(window.isVisible());
}

void TestLyricController::settingsDialogSurvivesWindowHide()
{
  // The modeless settings dialog must stay reachable while the window is
  // hidden by the host conditions: hiding the parent hides the dialog with
  // it (Qt propagates visibility to children), so
  // updateHiddenByHostConditions re-shows it explicitly — the re-enable path
  // must not strand the dialog. Verified on the offscreen platform: a child
  // window re-shown while its parent stays hidden does display.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  window.openSettingsDialog();
  auto* dialog = window.findChild<SettingsDialog*>();
  QVERIFY(dialog != nullptr);
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage) -- guarded by QVERIFY above.
  QVERIFY(dialog->isVisible());

  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.enable"), false));
  QVERIFY(!window.isVisible());
  QVERIFY(dialog->isVisible()); // Re-shown explicitly: still reachable.

  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.enable"), true));
  QVERIFY(window.isVisible());
  QVERIFY(dialog->isVisible());
}

void TestLyricController::settingsDialogPlaybackCheckboxesDriveSelector()
{
  // The four player.* lyric-selection keys are reachable from the settings
  // dialog: each checkbox mirrors its key on open and writes it on toggle,
  // and the controller re-selects the lyric live (translation/roma lines and
  // their swap, lxlrc vs plain lrc).
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  TrackSnapshot snapshot;
  snapshot.name = QStringLiteral("Playback");
  snapshot.lrc = QStringLiteral("[00:01.00]Plain");
  snapshot.lxlrc = QStringLiteral("[00:01.00]<0,500>Karaoke");
  snapshot.tlrc = QStringLiteral("[00:01.00]Translated");
  snapshot.rlrc = QStringLiteral("[00:01.00]Romanized");
  controller.setTrack(snapshot);

  window.openSettingsDialog();
  auto* dialog = window.findChild<SettingsDialog*>();
  if (dialog == nullptr)
    QFAIL("the settings dialog was not created");
  auto* translation =
    dialog->findChild<QCheckBox*>(QStringLiteral("player.isShowLyricTranslation"));
  auto* roma = dialog->findChild<QCheckBox*>(QStringLiteral("player.isShowLyricRoma"));
  auto* swap =
    dialog->findChild<QCheckBox*>(QStringLiteral("player.isSwapLyricTranslationAndRoma"));
  auto* lxlrc = dialog->findChild<QCheckBox*>(QStringLiteral("player.isPlayLxlrc"));
  if (translation == nullptr || roma == nullptr || swap == nullptr || lxlrc == nullptr)
    QFAIL("a playback checkbox is missing from the settings dialog");

  // Defaults on open: only lxlrc is on (Linux), so the karaoke lyric is
  // selected (the player keeps its word tags; the renderer strips them).
  QVERIFY(!translation->isChecked());
  QVERIFY(!roma->isChecked());
  QVERIFY(!swap->isChecked());
  QVERIFY(lxlrc->isChecked());
  QCOMPARE(controller.player()->lines().size(), 1);
  QCOMPARE(controller.player()->lines().at(0).text, QStringLiteral("<0,500>Karaoke"));
  QVERIFY(controller.player()->lines().at(0).extendedLyrics.isEmpty());

  translation->click();
  QCOMPARE(ctx.config.get(QStringLiteral("player.isShowLyricTranslation")).toBool(), true);
  QCOMPARE(controller.player()->lines().at(0).extendedLyrics,
           QStringList{QStringLiteral("Translated")});

  roma->click();
  QCOMPARE(ctx.config.get(QStringLiteral("player.isShowLyricRoma")).toBool(), true);
  QCOMPARE(controller.player()->lines().at(0).extendedLyrics,
           (QStringList{QStringLiteral("Romanized"), QStringLiteral("Translated")}));

  swap->click();
  QCOMPARE(ctx.config.get(QStringLiteral("player.isSwapLyricTranslationAndRoma")).toBool(), true);
  QCOMPARE(controller.player()->lines().at(0).extendedLyrics,
           (QStringList{QStringLiteral("Translated"), QStringLiteral("Romanized")}));

  lxlrc->click();
  QCOMPARE(ctx.config.get(QStringLiteral("player.isPlayLxlrc")).toBool(), false);
  QCOMPARE(controller.player()->lines().at(0).text, QStringLiteral("Plain"));

  // A config change made elsewhere is reflected the next time it opens.
  QVERIFY(ctx.config.set(QStringLiteral("player.isShowLyricRoma"), false));
  dialog->hide();
  window.openSettingsDialog();
  QVERIFY(!roma->isChecked());
}

void TestLyricController::settingsDialogAndGearFollowLanguage()
{
  // Every string in the settings dialog and the gear tooltip comes from the
  // language packs (reference keys or app-local lxlyrics__ keys): a live
  // common.langId switch retitles the dialog and the gear, and no control is
  // ever left showing a raw key (tr()'s unknown-key fallback).
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("en-us")));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  auto* gear = window.contentContainer()->findChild<QToolButton*>(QStringLiteral("settingsButton"));
  if (gear == nullptr)
    QFAIL("the control bar has no settings button");
  window.openSettingsDialog();
  auto* dialog = window.findChild<SettingsDialog*>();
  if (dialog == nullptr)
    QFAIL("the settings dialog was not created");

  const auto rawKeys = [dialog] {
    QStringList found;
    const auto check = [&found](const QString& text) {
      if (text.startsWith(QStringLiteral("lxlyrics__")) ||
          text.startsWith(QStringLiteral("setting__")))
        found.append(text);
    };
    for (const QWidget* widget : dialog->findChildren<QWidget*>()) {
      check(widget->toolTip());
      if (const auto* button = qobject_cast<const QAbstractButton*>(widget))
        check(button->text());
      else if (const auto* label = qobject_cast<const QLabel*>(widget))
        check(label->text());
      else if (const auto* group = qobject_cast<const QGroupBox*>(widget))
        check(group->title());
    }
    return found;
  };

  QCOMPARE(dialog->windowTitle(), QStringLiteral("Desktop Lyric Settings"));
  QCOMPARE(gear->toolTip(), QStringLiteral("Lyric settings"));
  QCOMPARE(rawKeys(), QStringList{});

  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("zh-cn")));
  QCOMPARE(dialog->windowTitle(), QStringLiteral("桌面歌词设置"));
  QCOMPARE(gear->toolTip(), QStringLiteral("歌词设置"));
  QCOMPARE(rawKeys(), QStringList{});

  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("zh-tw")));
  QCOMPARE(dialog->windowTitle(), QStringLiteral("桌面歌詞設定"));
  QCOMPARE(gear->toolTip(), QStringLiteral("歌詞設定"));
  QCOMPARE(rawKeys(), QStringList{});
}

void TestLyricController::settingsDialogLanguageSelectorWritesLangId()
{
  // The language radios write common.langId (a pack id, or null for "follow
  // system"); the write is queued so the rebuild it triggers never deletes
  // the clicked radio inside its own signal. Each rebuilt tree checks the
  // radio matching the stored value.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  QVERIFY(ctx.config.set(QStringLiteral("common.langId"), QStringLiteral("en-us")));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  window.openSettingsDialog();
  auto* dialog = window.findChild<SettingsDialog*>();
  if (dialog == nullptr)
    QFAIL("the settings dialog was not created");
  const auto radio = [dialog](const QString& id) {
    return dialog->findChild<QRadioButton*>(QStringLiteral("common.langId:") + id);
  };
  for (const QString& id : {QStringLiteral("auto"), QStringLiteral("zh-cn"),
                            QStringLiteral("zh-tw"), QStringLiteral("en-us")}) {
    if (radio(id) == nullptr)
      QFAIL(qPrintable(QStringLiteral("no language radio for ") + id));
  }
  QVERIFY(radio(QStringLiteral("en-us"))->isChecked());
  QCOMPARE(radio(QStringLiteral("auto"))->text(), QStringLiteral("Follow system"));

  radio(QStringLiteral("zh-cn"))->click();
  QTRY_COMPARE(ctx.config.get(QStringLiteral("common.langId")).toString(), QStringLiteral("zh-cn"));
  QCOMPARE(i18n.currentLanguage(), QStringLiteral("zh-cn"));
  QCOMPARE(dialog->windowTitle(), QStringLiteral("桌面歌词设置"));
  // The rebuilt tree: pack names stay untranslated, follow-system follows.
  QVERIFY(radio(QStringLiteral("zh-cn"))->isChecked());
  QCOMPARE(radio(QStringLiteral("en-us"))->text(), QStringLiteral("English"));
  QCOMPARE(radio(QStringLiteral("auto"))->text(), QStringLiteral("跟随系统"));

  radio(QStringLiteral("auto"))->click();
  QTRY_VERIFY(!ctx.config.get(QStringLiteral("common.langId")).isValid()); // Stored as null.
  QVERIFY(radio(QStringLiteral("auto"))->isChecked());
}

void TestLyricController::closeButtonRequestsClose()
{
  // The X button no longer quits directly: it emits closeRequested, and
  // LyricWindow animates the fade-out. The window's ctor connect starts the
  // 300 ms close fade here; the test ends before it completes and no quit
  // connection exists in the test binary, so teardown just stops the fade.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  // A visible window is required for QTest::mouseClick to deliver events
  // (the offscreen test platform handles show() fine).
  window.show();
  QVERIFY(QTest::qWaitForWindowExposed(&window));

  auto* bar = window.contentContainer()->findChild<ControlBar*>();
  QVERIFY(bar != nullptr);
  auto* closeButton = bar->findChild<QToolButton*>(QStringLiteral("closeButton"));
  QVERIFY(closeButton != nullptr);

  QSignalSpy spy(bar, &ControlBar::closeRequested);
  QTest::mouseClick(closeButton, Qt::LeftButton);
  QCOMPARE(spy.count(), 1);

  // The click's real side effect: the window's ctor wiring
  // (closeRequested -> animateClose) starts the 300 ms close fade. Safe to
  // assert here because the quit wiring lives only in main.cpp, never in the
  // test binary.
  QTRY_VERIFY(window.fadeFactor() < 0.5);
}

void TestLyricController::storedPositionRescue_data()
{
  // Offsets are relative to the primary screen's available area so the rows
  // hold on any platform screen size. "rescued" rows expect the stored
  // position clamped into that area; the others keep it untouched.
  QTest::addColumn<QPoint>("storedOffset");
  QTest::addColumn<bool>("rescued");
  QTest::newRow("on-screen kept") << QPoint(10, 20) << false;
  QTest::newRow("partly visible kept") << QPoint(-100, -50) << false;
  QTest::newRow("far right-bottom rescued") << QPoint(100000, 100000) << true;
  QTest::newRow("far left-top rescued") << QPoint(-100000, -100000) << true;
}

void TestLyricController::storedPositionRescue()
{
  // applyWindowGeometry trusts a stored x/y while it still intersects some
  // screen; one that drifted off every screen (monitor unplugged, resolution
  // change) is clamped back into the primary screen's available area — even
  // with desktopLyric.isLockScreen off — so the window is findable on start.
  QFETCH(QPoint, storedOffset);
  QFETCH(bool, rescued);

  const QRect available = primaryAvailableGeometry();
  if (!available.isValid())
    QSKIP("the platform reports no primary screen");

  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  QVERIFY(!ctx.config.isLockScreen());
  const QSize size(300, 200);
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.width"), size.width()));
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.height"), size.height()));
  const QPoint stored = available.topLeft() + storedOffset;
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.x"), stored.x()));
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.y"), stored.y()));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);

  window.show();
  QVERIFY(QTest::qWaitForWindowExposed(&window));

  QCOMPARE(window.size(), size);
  if (!rescued) {
    QCOMPARE(window.pos(), stored);
  } else {
    const QPoint expected(
      qBound(available.left(), stored.x(), available.x() + available.width() - size.width()),
      qBound(available.top(), stored.y(), available.y() + available.height() - size.height()));
    QCOMPARE(window.pos(), expected);
    QVERIFY(available.contains(window.geometry()));
  }

  ctx.config.loadDefaults(); // Leave defaults behind for the next AppContext.
}

void TestLyricController::lockScreenClampsWindowDrag()
{
  // desktopLyric.isLockScreen keeps a dragged window inside the primary
  // screen's available area, and the release persists the clamped position.
  // With the option off, the same drag is free to leave the screen.
  const QRect available = primaryAvailableGeometry();
  if (!available.isValid())
    QSKIP("the platform reports no primary screen");

  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  const QSize size(300, 200);
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.width"), size.width()));
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.height"), size.height()));
  const QPoint start = available.topLeft() + QPoint(40, 30);
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.x"), start.x()));
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.y"), start.y()));
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.isLockScreen"), true));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);

  window.show();
  QVERIFY(QTest::qWaitForWindowExposed(&window));
  QCOMPARE(window.pos(), start);

  const QPoint maxTopLeft(available.x() + available.width() - size.width(),
                          available.y() + available.height() - size.height());
  const QPoint grab = window.mapToGlobal(QPoint(150, 100));

  sendLeftMouse(&window, QEvent::MouseButtonPress, grab);
  sendLeftMouse(&window, QEvent::MouseMove, grab + QPoint(100000, 100000));
  QCOMPARE(window.pos(), maxTopLeft);
  sendLeftMouse(&window, QEvent::MouseMove, grab - QPoint(100000, 100000));
  QCOMPARE(window.pos(), available.topLeft());
  // Inside the area the drag follows the cursor exactly.
  sendLeftMouse(&window, QEvent::MouseMove, grab + QPoint(5, 7));
  QCOMPARE(window.pos(), start + QPoint(5, 7));
  sendLeftMouse(&window, QEvent::MouseMove, grab + QPoint(100000, 0));
  QCOMPARE(window.pos(), QPoint(maxTopLeft.x(), start.y()));
  sendLeftMouse(&window, QEvent::MouseButtonRelease, grab + QPoint(100000, 0));

  // The release saved the clamped position, not the cursor's.
  QCOMPARE(ctx.config.get(QStringLiteral("desktopLyric.x")).toInt(), maxTopLeft.x());
  QCOMPARE(ctx.config.get(QStringLiteral("desktopLyric.y")).toInt(), start.y());

  // isLockScreen off: no clamp.
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.isLockScreen"), false));
  const QPoint before = window.pos();
  const QPoint grab2 = window.mapToGlobal(QPoint(150, 100));
  sendLeftMouse(&window, QEvent::MouseButtonPress, grab2);
  sendLeftMouse(&window, QEvent::MouseMove, grab2 + QPoint(500, 0));
  QCOMPARE(window.pos(), before + QPoint(500, 0));
  sendLeftMouse(&window, QEvent::MouseButtonRelease, grab2 + QPoint(500, 0));
  QCOMPARE(ctx.config.get(QStringLiteral("desktopLyric.x")).toInt(), before.x() + 500);

  ctx.config.loadDefaults(); // Leave defaults behind for the next AppContext.
}

void TestLyricController::lockScreenClampsResize()
{
  // The edge/corner grips resize through the same clamp: with
  // desktopLyric.isLockScreen on, no edge can leave the primary screen's
  // available area, and the release persists the clamped bounds. Locking the
  // window hides the grips.
  const QRect available = primaryAvailableGeometry();
  if (!available.isValid())
    QSKIP("the platform reports no primary screen");

  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  QVERIFY(!ctx.config.isLock());
  const QSize size(300, 200);
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.width"), size.width()));
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.height"), size.height()));
  const QPoint start = available.topLeft() + QPoint(60, 50);
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.x"), start.x()));
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.y"), start.y()));
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.isLockScreen"), true));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);

  window.show();
  QVERIFY(QTest::qWaitForWindowExposed(&window));
  QCOMPARE(window.geometry(), QRect(start, size));

  // Bottom-right grip pulled far past the screen: right/bottom stop at the
  // available area's edges, left/top stay put.
  QWidget* bottomRight =
    resizeHandleAt(window, Qt::SizeFDiagCursor, QPoint(size.width() - 1, size.height() - 1));
  if (bottomRight == nullptr)
    QFAIL("no bottom-right resize grip");
  QVERIFY(bottomRight->isVisible());
  const QPoint brGrab = window.mapToGlobal(QPoint(size.width() - 1, size.height() - 1));
  sendLeftMouse(bottomRight, QEvent::MouseButtonPress, brGrab);
  sendLeftMouse(bottomRight, QEvent::MouseMove, brGrab + QPoint(100000, 100000));
  QCOMPARE(window.geometry().topLeft(), start);
  QCOMPARE(window.geometry().right(), available.right());
  QCOMPARE(window.geometry().bottom(), available.bottom());
  sendLeftMouse(bottomRight, QEvent::MouseButtonRelease, brGrab + QPoint(100000, 100000));

  const QSize grown = window.size();
  QCOMPARE(ctx.config.get(QStringLiteral("desktopLyric.width")).toInt(), grown.width());
  QCOMPARE(ctx.config.get(QStringLiteral("desktopLyric.height")).toInt(), grown.height());

  // Top-left grip pulled far the other way: left/top stop at the area's
  // origin, right/bottom stay put.
  const QRect beforeTopLeft = window.geometry();
  QWidget* topLeft = resizeHandleAt(window, Qt::SizeFDiagCursor, QPoint(0, 0));
  if (topLeft == nullptr)
    QFAIL("no top-left resize grip");
  const QPoint tlGrab = window.mapToGlobal(QPoint(0, 0));
  sendLeftMouse(topLeft, QEvent::MouseButtonPress, tlGrab);
  sendLeftMouse(topLeft, QEvent::MouseMove, tlGrab - QPoint(100000, 100000));
  QCOMPARE(window.geometry().topLeft(), available.topLeft());
  QCOMPARE(window.geometry().bottomRight(), beforeTopLeft.bottomRight());
  sendLeftMouse(topLeft, QEvent::MouseButtonRelease, tlGrab - QPoint(100000, 100000));
  QCOMPARE(ctx.config.get(QStringLiteral("desktopLyric.x")).toInt(), available.x());
  QCOMPARE(ctx.config.get(QStringLiteral("desktopLyric.y")).toInt(), available.y());

  // Locking hides every grip, so a locked window cannot be resized.
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.isLock"), true));
  QVERIFY(!bottomRight->isVisible());
  QVERIFY(!topLeft->isVisible());

  ctx.config.loadDefaults(); // Leave defaults behind for the next AppContext.
}

void TestLyricController::enablingLockScreenClampsWindow()
{
  // Turning desktopLyric.isLockScreen on pulls a window that hangs over the
  // edge of the primary screen back inside it, and while it is on a config
  // size larger than the available area is capped to it.
  const QRect available = primaryAvailableGeometry();
  if (!available.isValid())
    QSKIP("the platform reports no primary screen");

  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  QVERIFY(!ctx.config.isLockScreen());
  const QSize size(300, 200);
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.width"), size.width()));
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.height"), size.height()));
  // Partly past the right edge: still intersects the screen, so it is kept.
  const QPoint overhang(available.x() + available.width() - 100, available.y() + 40);
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.x"), overhang.x()));
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.y"), overhang.y()));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);

  window.show();
  QVERIFY(QTest::qWaitForWindowExposed(&window));
  QCOMPARE(window.pos(), overhang);

  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.isLockScreen"), true));
  QCOMPARE(window.pos(), QPoint(available.x() + available.width() - size.width(), overhang.y()));
  QVERIFY(available.contains(window.geometry()));

  // A config size wider/taller than the area is capped while it is on.
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.width"), available.width() + 500));
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.height"), available.height() + 500));
  QCOMPARE(window.size(), available.size());

  ctx.config.loadDefaults(); // Leave defaults behind for the next AppContext.
}

void TestLyricController::unlockedControlBarStaysVisible()
{
  // Reference #main:hover .control-bar — the control bar is visible only
  // while the pointer is over the unlocked window. It fades in (300 ms) on
  // enter and out (500 ms) on leave; a locked bar stays hidden. This test
  // drives the production enter/leave handlers directly so it does not
  // depend on the real cursor position.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Default isLock=false: the bar must be hover-revealed.
  TranslationManager i18n(ctx.config);
  TestLyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  auto* bar = window.contentContainer()->findChild<ControlBar*>();
  QVERIFY(bar != nullptr);

  // Unlocked: widget is visible. Force a known non-hover state first so the
  // test does not depend on where the real cursor sits at startup.
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage) -- guarded by QVERIFY above.
  QVERIFY(bar->isVisible());
  QEvent leave0(QEvent::Leave);
  window.leaveEvent(&leave0);
  QTRY_VERIFY_WITH_TIMEOUT(bar->currentOpacity() < 0.01, 1000);

  // Hover in: fade to the 0.8 ceiling.
  QEnterEvent enterEv(QPointF(10, 10), QPointF(10, 10), QPointF(10, 10));
  window.enterEvent(&enterEv);
  QTRY_VERIFY_WITH_TIMEOUT(bar->currentOpacity() > 0.79, 1000);
  QVERIFY(bar->isVisible());

  // Hover out: fade back to 0.
  QEvent leave(QEvent::Leave);
  window.leaveEvent(&leave);
  QTRY_VERIFY_WITH_TIMEOUT(bar->currentOpacity() < 0.01, 1000);
  QVERIFY(bar->isVisible()); // Still in layout, just transparent.

  // Locking hides the bar entirely (widget hidden, not just transparent).
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.isLock"), true));
  QVERIFY(!bar->isVisible());

  // Unlocking brings it back, still hover-gated (opacity 0 until next enter).
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.isLock"), false));
  QVERIFY(bar->isVisible());
  // The unlock's showEvent may have seeded from cursor position; force leave
  // to get back to 0 deterministically.
  window.leaveEvent(&leave0);
  QTRY_VERIFY_WITH_TIMEOUT(bar->currentOpacity() < 0.01, 1000);

  // One more hover to prove the gate re-armed.
  window.enterEvent(&enterEv);
  QTRY_VERIFY_WITH_TIMEOUT(bar->currentOpacity() > 0.79, 1000);
  window.leaveEvent(&leave);
  QTRY_VERIFY_WITH_TIMEOUT(bar->currentOpacity() < 0.01, 1000);
}

void TestLyricController::playbackRateBoundaryRejectsInvalid()
{
  // Defense in depth (hunt 2, F): the controller is the protocol boundary —
  // invalid rates are dropped here and must never reach the player's clock.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  // Config default player.playbackRate = 1.0, applied through the boundary
  // in the controller ctor.
  QCOMPARE(controller.player()->playbackRate(), 1.0);

  controller.setPlaybackRate(0.0);
  QCOMPARE(controller.player()->playbackRate(), 1.0);
  controller.setPlaybackRate(-1.0);
  QCOMPARE(controller.player()->playbackRate(), 1.0);
  controller.setPlaybackRate(std::numeric_limits<double>::quiet_NaN());
  QCOMPARE(controller.player()->playbackRate(), 1.0);
  controller.setPlaybackRate(std::numeric_limits<double>::infinity());
  QCOMPARE(controller.player()->playbackRate(), 1.0);
  controller.setPlaybackRate(42.0); // Out of the supported 0.25..4.0 range.
  QCOMPARE(controller.player()->playbackRate(), 1.0);

  // A valid rate still flows through and re-anchors (existing behavior).
  controller.setPlaybackRate(2.0);
  QCOMPARE(controller.player()->playbackRate(), 2.0);
}

void TestLyricController::animateCloseFadesThenSignals()
{
  // animateClose drives the usual 300 ms content fade to 0.0 and then emits
  // closeAnimationFinished (main.cpp quits the app on it; no such connection
  // exists here, so the test only watches the signal).
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  QSignalSpy spy(&window, &LyricWindow::closeAnimationFinished);
  window.animateClose();

  QElapsedTimer timer;
  timer.start();
  while (spy.count() == 0 && timer.elapsed() < 1000)
    QTest::qWait(25);

  QCOMPARE(spy.count(), 1);
  QVERIFY(window.fadeFactor() < 0.02);
}

void TestLyricController::normalFaintDoesNotEmitCloseFinished()
{
  // NEGATIVE regression: pause-faint (faint/unfaint) completes both fade
  // directions without ever emitting closeAnimationFinished. Guards against
  // moving the finished-connection into the ctor or losing the m_closing
  // gate — the fade cycle must stay a pure content fade with zero close
  // signals.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  QSignalSpy spy(&window, &LyricWindow::closeAnimationFinished);

  window.faint();
  QTRY_VERIFY(window.fadeFactor() < 0.1);

  window.unfaint();
  QTRY_VERIFY(window.fadeFactor() > 0.99);

  QCOMPARE(spy.count(), 0);
}

void TestLyricController::closeDuringFaintStillFadesOut()
{
  // The enter/leave retarget class: a fade-up attempt while the close
  // animation runs must be ignored (enterEvent/leaveEvent hit the same
  // animateFadeTo choke point, only reachable through unfaint() here), so
  // the close still completes exactly once and the window stays faded out.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  window.faint();
  QTRY_VERIFY(window.fadeFactor() < 0.1);

  QSignalSpy spy(&window, &LyricWindow::closeAnimationFinished);
  window.animateClose();
  window.unfaint(); // Fade-up attempt during close: must be blocked.

  QElapsedTimer timer;
  timer.start();
  while (spy.count() == 0 && timer.elapsed() < 1000)
    QTest::qWait(25);

  QCOMPARE(spy.count(), 1);
  QVERIFY(window.fadeFactor() < 0.02);
}

void TestLyricController::chokePointBlocksHoverFadeUpDuringClose()
{
  // REAL choke-point regression: enterEvent/leaveEvent call animateFadeTo
  // directly (bypassing faint/unfaint), so only the m_closing guard inside
  // animateFadeTo can stop a hover retarget from cancelling the close fade
  // (which would quit the app with the window fully visible). The synthetic
  // QEnterEvent drives the exact production hover path through the exposed
  // protected handler.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  TestLyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  // faint() sets m_shouldBeFaint, so a hover enter would normally brighten
  // the window back to full opacity.
  window.faint();
  QTRY_VERIFY(window.fadeFactor() < 0.1);

  QSignalSpy spy(&window, &LyricWindow::closeAnimationFinished);
  window.animateClose();

  // Hover retarget during the close fade: without the choke point this would
  // animate back to 1.0 and the app would quit fully visible.
  QEnterEvent enter(QPointF(0, 0), QPointF(0, 0), QPointF(0, 0));
  window.enterEvent(&enter);
  QTest::qWait(50);

  // Still fading down, not retargeted upward.
  QVERIFY(window.fadeFactor() < 0.1);
  QTRY_COMPARE(spy.count(), 1);
}

void TestLyricController::animateCloseReentryIsNoOp()
{
  // Idempotence: a second animateClose() during the running close fade
  // early-returns on m_closing, so exactly one closeAnimationFinished fires.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // Idempotent; the ctor already loaded them.
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  QSignalSpy spy(&window, &LyricWindow::closeAnimationFinished);
  window.animateClose();
  window.animateClose();

  QElapsedTimer timer;
  timer.start();
  while (spy.count() == 0 && timer.elapsed() < 1000)
    QTest::qWait(25);

  QCOMPARE(spy.count(), 1);
}

void TestLyricController::closedWindowComesBackFullyDrawn()
{
  // The X button hides the window now instead of quitting, so the fade has to
  // be undone for the next time the lyrics are shown.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);

  QSignalSpy spy(&window, &LyricWindow::closeAnimationFinished);
  window.animateClose();
  QTRY_COMPARE(spy.count(), 1);
  window.resetClose();
  QCOMPARE(window.fadeFactor(), 1.0);

  window.animateClose(); // And it can be closed again.
  QTRY_COMPARE(spy.count(), 2);
}

void TestLyricController::hidesWithoutAPlayer()
{
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n, /*hasPlayer=*/false);
  QVERIFY(!window.isVisible());
  window.setHasPlayer(true);
  QVERIFY(window.isVisible());
  ctx.config.set(QStringLiteral("desktopLyric.enable"), false);
  QVERIFY(!window.isVisible());
  window.setHasPlayer(false);
  window.setHasPlayer(true); // A player coming back does not undo "hidden".
  QVERIFY(!window.isVisible());
}

void TestLyricController::pauseFaintSurvivesLockToggle()
{
  // Regression (restart-brightening): the pause-faint must survive a lock
  // toggle. updateHoverHidePolling() runs on desktopLyric.isLock changes;
  // before the fix it unconditionally unfainted, so a paused window went
  // bright until the next play-state message (which never comes while
  // paused).
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  window.faint();
  QTRY_VERIFY(window.fadeFactor() < 0.1);

  ctx.config.set(QStringLiteral("desktopLyric.isLock"), true); // -> updateHoverHidePolling
  QTest::qWait(400);                  // Let any (buggy) unfade run to completion.
  QVERIFY(window.fadeFactor() < 0.1); // Still dimmed: the pause-faint survives.

  ctx.config.set(QStringLiteral("desktopLyric.isLock"), false);
  QTest::qWait(400);
  QVERIFY(window.fadeFactor() < 0.1); // Still dimmed after the toggle round-trip.

  window.unfaint(); // Sanity: the machinery still restores full brightness.
  QTRY_VERIFY(window.fadeFactor() > 0.99);
}

void TestLyricController::pauseFaintSurvivesShowCycle()
{
  // The reported bug: paused dimmed lyrics become bright again after a
  // display restart (re-show). showEvent -> updateHoverHidePolling used to
  // unfaint unconditionally; the pause-faint must survive the re-show.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  // Lock the window so faint()'s hover rule (!isLock && underMouse()) cannot
  // brighten it when the real desktop cursor happens to be over the default
  // geometry — on Wayland the compositor ignores move(), so geometry-parking
  // cannot make this deterministic. The showEvent -> updateHoverHidePolling
  // path under test is unaffected (hoverHide is off -> inactive branch
  // regardless of lock).
  ctx.config.set(QStringLiteral("desktopLyric.isLock"), true);

  window.show(); // showEvent -> updateHoverHidePolling (hover-hide off by default).
  window.faint();
  QTRY_VERIFY(window.fadeFactor() < 0.1);

  window.hide();
  window.show(); // The display restart: showEvent fires updateHoverHidePolling again.
  QTest::qWait(400);
  QVERIFY(window.fadeFactor() < 0.1); // Still dimmed.
}

void TestLyricController::pauseFaintSurvivesHoverPollWhileLocked()
{
  // Hover-hide poll path: while hover-hide is active (locked) the 500 ms
  // cursor poll runs. A cursor-outside tick must clear only the hover source;
  // a live pause-faint must keep the window dimmed (reference
  // hide: isHide || isHoverHide).
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  TranslationManager i18n(ctx.config);
  TestLyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  ctx.config.set(QStringLiteral("desktopLyric.isLock"), true);
  ctx.config.set(QStringLiteral("desktopLyric.isHoverHide"), true); // Arms the 500 ms poll.

  // pollHoverHide self-stops while hidden, so the window must be shown for
  // the cursor check to run at all. Park it far away first: on the offscreen
  // test platform the cursor stays at (0,0), which can never fall inside that
  // geometry, so the poll deterministically takes the cursor-outside branch
  // (show() alone could land the cursor inside the default geometry and pass
  // pre-fix for the wrong reason).
  window.show();
  window.move(-100000, -100000);

  window.faint();
  QTRY_VERIFY(window.fadeFactor() < 0.1);

  // On the offscreen test platform the cursor is fixed at (0,0), which can
  // never fall inside the parked geometry; a WM that clamps the parked window
  // back on-screen would silently disarm the cursor-outside branch below, so
  // assert the precondition instead of letting discrimination degrade.
  QVERIFY(!window.frameGeometry().contains(QCursor::pos()));

  // Drive the poll directly: a cursor-outside tick must clear only the hover
  // source and leave the pause-faint dimmed.
  window.pollHoverHide();
  QTest::qWait(400);                  // Let any (buggy) unfade run to completion.
  QVERIFY(window.fadeFactor() < 0.1); // Poll must NOT brighten the paused window.
}

void TestLyricController::pauseHideAutoFaintsAtStartup()
{
  // Reference parity: usePauseHide.ts watches isPlay with immediate:true and
  // the store defaults isPlay=false — a freshly loaded window is treated as
  // paused and faints after 200 ms. This keeps a RESTARTED display dimmed
  // while the music is paused even before the first set_info/set_status
  // arrives (or if the host is unreachable).
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults(); // desktopLyric.pauseHide defaults to true.
  PauseHide pauseHide(ctx.config);

  QSignalSpy faintSpy(&pauseHide, &PauseHide::faintRequested);
  QTRY_COMPARE(faintSpy.count(), 1); // Fires ~200 ms after construction.
}

void TestLyricController::pauseHideStartupFaintCancelledByPlay()
{
  // The startup faint must be cancelled when playback is reported playing —
  // a playing window must not dim 200 ms after load (set_info(isPlay=true)
  // arrives during the delay).
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  PauseHide pauseHide(ctx.config);

  QSignalSpy faintSpy(&pauseHide, &PauseHide::faintRequested);
  pauseHide.setPlayState(true); // Play resumed during the startup delay.
  QTest::qWait(400);            // Past the 200 ms delay.
  QCOMPARE(faintSpy.count(), 0);

  pauseHide.setPlayState(false); // Now pause: the 200 ms faint must fire.
  QTRY_COMPARE(faintSpy.count(), 1);
}

void TestLyricController::pauseHideEnableMidSessionFaintsWhenPaused()
{
  // Mid-session symmetry: enabling desktopLyric.pauseHide while playback is
  // paused must faint after the 200 ms delay — the reference outer watcher
  // re-applies the current isPlay on every enable. A bare return on enable
  // would leave the window bright until the next play-state message (which
  // never comes while paused). DesktopLyricConfig loads defaults in its ctor
  // and PauseHide reads the key in its ctor, so the disabled state must be
  // set BEFORE constructing.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.pauseHide"), false));
  PauseHide pauseHide(ctx.config);

  QSignalSpy faintSpy(&pauseHide, &PauseHide::faintRequested);
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.pauseHide"), true));
  QTRY_VERIFY(faintSpy.count() >= 1); // Fires ~200 ms after enable.
}

void TestLyricController::pauseHideEnableMidSessionStaysBrightWhenPlaying()
{
  // The flip side: enabling pauseHide while playback is reported PLAYING must
  // not faint. setPlayState(true) is recorded while disabled (the re-enable
  // must see the current state, not the isPlay=false default), so this guards
  // the enable branch from fainting on a stale default.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.pauseHide"), false));
  PauseHide pauseHide(ctx.config);

  QSignalSpy faintSpy(&pauseHide, &PauseHide::faintRequested);
  pauseHide.setPlayState(true); // Recorded while disabled; applies on enable.
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.pauseHide"), true));
  QTest::qWait(400);              // Past the 200 ms delay.
  QVERIFY(faintSpy.count() == 0); // Enabling while playing must NOT faint.
}

void TestLyricController::spectrumBackdropCoversWindowAndPaintsFrames()
{
  // Regression (the reported bug: "the audio visualization is empty"): the
  // window draws the analyser as a full-window backdrop behind the lyric
  // lines, and it actually paints. The removed design gave the spectrum its
  // own QGraphicsOpacityEffect nested inside the content container's fade
  // effect, and Qt silently drops every paint a nested-effect child makes —
  // the backdrop stayed empty while frames kept arriving (measured: ~25 fps of
  // frames, zero painted pixels, X11 and offscreen).
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  // The backdrop is hidden unless desktopLyric.audioVisualization is on, and
  // the window reads that key when it is constructed.
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.audioVisualization"), true));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  auto* spectrum = window.spectrumWidget();
  auto* renderer = window.contentContainer()->findChild<LyricRenderer*>();
  QVERIFY(spectrum != nullptr);
  QVERIFY(renderer != nullptr);

  // Reference .content { inset: 0 } on the #main backdrop: the visualizer
  // covers the whole content area instead of taking a strip out of the lyric
  // layout, which used to squeeze the renderer to nothing at small heights.
  QCOMPARE(spectrum->geometry(), window.contentContainer()->rect());
  QVERIFY(spectrum->geometry().contains(renderer->geometry()));
  QVERIFY(spectrum->testAttribute(Qt::WA_TransparentForMouseEvents));

  window.show();
  const QImage before = window.grab().toImage();
  spectrum->setAnalyserData(QByteArray(128, char(220))); // One plausible frame.
  spectrum->setActive(true);
  const QImage after = window.grab().toImage();
  QVERIFY(spectrum->isVisible());

  // The bars are bottom-anchored, so the bottom fifth of the window must gain
  // painted pixels. Nothing else is drawn there (no track is set).
  int painted = 0;
  const int firstRow = after.height() * 4 / 5;
  for (int y = firstRow; y < after.height(); ++y) {
    for (int x = 0; x < after.width(); ++x) {
      if (qAlpha(after.pixel(x, y)) > qAlpha(before.pixel(x, y)) + 4)
        ++painted;
    }
  }
  QVERIFY(painted > 200);
}

void TestLyricController::spectrumRequestsStopWhileHidden()
{
  // A hidden lyric window must not keep pulling analyser frames: every request
  // costs the host an FFT, and the hidden window cannot show the result. The
  // loop runs only while the widget is active AND visible; showing it again
  // resumes the pull.
  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  // The backdrop (and therefore the loop) is off unless the setting is on.
  QVERIFY(ctx.config.set(QStringLiteral("desktopLyric.audioVisualization"), true));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  auto* spectrum = window.spectrumWidget();
  QVERIFY(spectrum != nullptr);
  QSignalSpy requested(spectrum, &SpectrumWidget::analyserDataRequested);

  window.show();
  spectrum->setActive(true);
  QCOMPARE(requested.count(), 1);                        // First request is immediate.
  QTRY_VERIFY_WITH_TIMEOUT(requested.count() >= 2, 500); // 40 ms cadence.

  window.hide();
  const int whileHidden = requested.count();
  QTest::qWait(250); // Several ticks' worth.
  QCOMPARE(requested.count(), whileHidden);

  window.show();
  QTRY_VERIFY_WITH_TIMEOUT(requested.count() > whileHidden, 500);
}

void TestLyricController::spectrumGateFollowsPlayAndSetting()
{
  // One gate drives the request loop for every transport: the visualizer pulls
  // only while the source reports playing AND
  // desktopLyric.audioVisualization is on.
  const QString kVisualization = QStringLiteral("desktopLyric.audioVisualization");

  AppContext ctx(CliOptions{});
  ctx.config.loadDefaults();
  QVERIFY(ctx.config.set(kVisualization, true));
  TranslationManager i18n(ctx.config);
  LyricWindow window(ctx.config, i18n);
  LyricController controller(ctx, window);

  auto* spectrum = window.spectrumWidget();
  QVERIFY(spectrum != nullptr);
  QSignalSpy requested(spectrum, &SpectrumWidget::analyserDataRequested);

  TestSpectrumTransport transport;
  SpectrumBridge bridge(spectrum, &transport, ctx.config);
  window.show();
  QTest::qWait(150);
  QCOMPARE(requested.count(), 0); // Enabled but not playing: still idle.

  transport.setPlaying(true);
  QTRY_VERIFY_WITH_TIMEOUT(requested.count() >= 1, 500); // Playing and enabled.
  QVERIFY(transport.requests() >= 1);                    // Requests reach the source.

  transport.setPlaying(false); // Pause stops the loop (the widget stays visible).
  QTest::qWait(150);
  const int paused = requested.count();
  QTest::qWait(200);
  QCOMPARE(requested.count(), paused);

  transport.setPlaying(true);
  QTRY_VERIFY_WITH_TIMEOUT(requested.count() > paused, 500);

  ctx.config.set(kVisualization, false); // Turning the setting off stops it too.
  QTest::qWait(150);
  const int disabled = requested.count();
  QTest::qWait(200);
  QCOMPARE(requested.count(), disabled);
}

QTEST_MAIN(TestLyricController)
#include "tst_controller.moc"
