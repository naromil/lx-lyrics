/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#include <QFile>
#include <QLocalServer>
#include <QLocalSocket>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <memory>

#include "host/feedrelay.h"
#include "host/playerhub.h"

namespace {

// A player as the hub sees it: a socket that speaks protocol v2 lines.
class FakePlayer {
public:
  FakePlayer(const QString& path, const char* name)
  {
    m_socket.connectToServer(path);
    m_connected = m_socket.waitForConnected(2000);
    send(QByteArray("{\"v\":2,\"action\":\"hello\",\"host\":\"") + name + "\"}");
  }
  void send(const QByteArray& line)
  {
    m_socket.write(line + '\n');
    m_socket.flush();
  }
  void track(const char* title, bool playing, int ms = 0)
  {
    send(QByteArray("{\"v\":2,\"action\":\"set_info\",\"name\":\"") + title +
         "\",\"lrc\":\"[00:01.00]x\",\"isPlay\":" + (playing ? "true" : "false") +
         ",\"played_time\":" + QByteArray::number(ms) + "}");
  }
  void leave() { m_socket.disconnectFromServer(); }
  bool connected() const { return m_connected; }
  QLocalSocket& socket() { return m_socket; }

private:
  QLocalSocket m_socket;
  bool m_connected = false;
};

// The adapter's end of the relay's pipes.
class FakePipe : public QIODevice {
public:
  FakePipe() { open(QIODevice::ReadWrite | QIODevice::Unbuffered); }
  bool isSequential() const override { return true; }
  qint64 bytesAvailable() const override { return m_in.size() + QIODevice::bytesAvailable(); }
  void feed(const QByteArray& line)
  {
    m_in += line + '\n';
    emit readyRead();
  }
  void finish() { emit readChannelFinished(); }
  QByteArray written;

protected:
  qint64 readData(char* data, qint64 maxSize) override
  {
    const qint64 count = qMin<qint64>(maxSize, m_in.size());
    memcpy(data, m_in.constData(), static_cast<size_t>(count));
    m_in.remove(0, count);
    return count;
  }
  qint64 writeData(const char* data, qint64 size) override
  {
    written.append(data, size);
    return size;
  }

private:
  QByteArray m_in;
};

constexpr const char* kHello = "{\"v\":2,\"action\":\"hello\",\"host\":\"a\"}";

} // namespace

class TestHub : public QObject {
  Q_OBJECT

private slots:
  void init()
  {
    m_dir = std::make_unique<QTemporaryDir>();
    m_path = m_dir->filePath(QStringLiteral("app.sock"));
  }

  void followsTheLastPlayerToStart();
  void switchesBackWhenTheFollowedPlayerLeaves();
  void onePlayersProtocolErrorLeavesTheOthers();
  void replacesAStaleSocketFile();
  void relayAsksForAnAppOnceAndReplaysTheState();
  void relayWaitsForAnAppThatWasQuit();
  void relayEndsWhenTheAppRefusesTheFeed();
  void relayCarriesTheAppsRequestsBack();

private: // NOLINT(readability-redundant-access-specifiers): moc needs it after the slots
  std::unique_ptr<QTemporaryDir> m_dir;
  QString m_path;
};

void TestHub::followsTheLastPlayerToStart()
{
  PlayerHub hub;
  QVERIFY(hub.listen(m_path));
  QSignalSpy info(&hub, &PlayerHub::infoReceived);
  const auto lastTitle = [&info] {
    return info.isEmpty() ? QString() : info.last().first().value<TrackSnapshot>().name;
  };

  FakePlayer a(m_path, "a");
  QVERIFY(a.connected());
  QTest::qWait(50);
  QVERIFY(!hub.hasPlayer()); // Connected, but nothing to show yet.
  a.track("one", true);
  QTRY_COMPARE(lastTitle(), QStringLiteral("one"));
  QCOMPARE(info.count(), 1);
  QCOMPARE(hub.playerName(), QStringLiteral("a"));

  FakePlayer b(m_path, "b");
  b.track("two", false); // Open but paused: does not take over.
  a.track("one again", true);
  QTRY_COMPARE(lastTitle(), QStringLiteral("one again"));
  QCOMPARE(hub.playerName(), QStringLiteral("a"));

  b.send("{\"v\":2,\"action\":\"set_play\",\"time\":4000}");
  QTRY_COMPARE(hub.playerName(), QStringLiteral("b"));
  QCOMPARE(lastTitle(), QStringLiteral("two"));
  QVERIFY(info.last().first().value<TrackSnapshot>().playedTimeMs >= 4000);

  // a keeps playing and reporting; that is not a new start.
  const auto count = info.count();
  a.send("{\"v\":2,\"action\":\"set_status\",\"isPlay\":true,\"played_time\":9000}");
  QTest::qWait(50);
  QCOMPARE(hub.playerName(), QStringLiteral("b"));
  QCOMPARE(info.count(), count);
}

void TestHub::switchesBackWhenTheFollowedPlayerLeaves()
{
  PlayerHub hub;
  QVERIFY(hub.listen(m_path));
  QSignalSpy info(&hub, &PlayerHub::infoReceived);
  FakePlayer a(m_path, "a");
  a.track("one", true, 10000);
  QTRY_COMPARE(hub.playerName(), QStringLiteral("a"));
  FakePlayer b(m_path, "b");
  b.track("two", true);
  QTRY_COMPARE(hub.playerName(), QStringLiteral("b"));

  QTest::qWait(120);
  b.leave();
  QTRY_COMPARE(hub.playerName(), QStringLiteral("a"));
  const auto back = info.last().first().value<TrackSnapshot>();
  QCOMPARE(back.name, QStringLiteral("one"));
  QVERIFY(back.isPlay);
  QVERIFY2(back.playedTimeMs >= 10100, "the position kept running while another was followed");

  QSignalSpy stopped(&hub, &PlayerHub::stopReceived);
  a.leave();
  QTRY_VERIFY(!hub.hasPlayer());
  QCOMPARE(stopped.count(), 1);
}

void TestHub::onePlayersProtocolErrorLeavesTheOthers()
{
  PlayerHub hub;
  QVERIFY(hub.listen(m_path));
  FakePlayer good(m_path, "good");
  good.track("one", true);
  QTRY_COMPARE(hub.playerName(), QStringLiteral("good"));
  FakePlayer bad(m_path, "bad");
  bad.send("{\"v\":2,\"action\":\"nonsense\"}");
  QTRY_COMPARE(bad.socket().state(), QLocalSocket::UnconnectedState);
  QCOMPARE(hub.playerName(), QStringLiteral("good"));
}

void TestHub::replacesAStaleSocketFile()
{
  QFile stale(m_path);
  QVERIFY(stale.open(QIODevice::WriteOnly));
  stale.close();
  PlayerHub hub;
  QVERIFY(hub.listen(m_path));
  FakePlayer a(m_path, "a");
  QVERIFY(a.connected());
}

void TestHub::relayAsksForAnAppOnceAndReplaysTheState()
{
  FakePipe in;
  FakePipe out;
  FeedRelay relay(&in, &out, m_path);
  QSignalSpy needed(&relay, &FeedRelay::appNeeded);
  relay.start();
  in.feed(kHello);
  in.feed("{\"v\":2,\"action\":\"set_info\",\"name\":\"old\"}");
  in.feed("{\"v\":2,\"action\":\"set_pause\"}");
  in.feed("{\"v\":2,\"action\":\"set_info\",\"name\":\"new\"}");
  in.feed("{\"v\":2,\"action\":\"set_play\",\"time\":1500}");
  QTRY_COMPARE(needed.count(), 1);
  QTest::qWait(250); // Several retries later it has still asked only once.
  QCOMPARE(needed.count(), 1);

  PlayerHub hub; // The app comes up.
  QSignalSpy info(&hub, &PlayerHub::infoReceived);
  QVERIFY(hub.listen(m_path));
  QTRY_VERIFY(hub.isPlaying());
  QCOMPARE(info.last().first().value<TrackSnapshot>().name, QStringLiteral("new"));
}

void TestHub::relayWaitsForAnAppThatWasQuit()
{
  auto hub = std::make_unique<PlayerHub>();
  QVERIFY(hub->listen(m_path));
  FakePipe in;
  FakePipe out;
  FeedRelay relay(&in, &out, m_path);
  QSignalSpy needed(&relay, &FeedRelay::appNeeded);
  QSignalSpy finished(&relay, &FeedRelay::finished);
  relay.start();
  in.feed(kHello);
  in.feed("{\"v\":2,\"action\":\"set_info\",\"name\":\"song\",\"isPlay\":true}");
  QTRY_VERIFY(hub->hasPlayer());

  hub.reset(); // The user quit the app: it is not started again behind their back.
  QTest::qWait(600);
  QCOMPARE(needed.count(), 0);
  QCOMPARE(finished.count(), 0);

  hub = std::make_unique<PlayerHub>(); // They open it again: the song is there.
  QVERIFY(hub->listen(m_path));
  QTRY_VERIFY(hub->isPlaying());

  in.finish(); // The player quits.
  QTRY_COMPARE(finished.count(), 1);
  QCOMPARE(finished.first().first().toInt(), 0);
  QTRY_VERIFY(!hub->hasPlayer());
}

void TestHub::relayEndsWhenTheAppRefusesTheFeed()
{
  PlayerHub hub;
  QVERIFY(hub.listen(m_path));
  FakePipe in;
  FakePipe out;
  FeedRelay relay(&in, &out, m_path);
  QSignalSpy finished(&relay, &FeedRelay::finished);
  relay.start();
  in.feed("{\"v\":1,\"action\":\"hello\"}");
  QTRY_COMPARE(finished.count(), 1);
  QCOMPARE(finished.first().first().toInt(), 1);
}

void TestHub::relayCarriesTheAppsRequestsBack()
{
  PlayerHub hub;
  QVERIFY(hub.listen(m_path));
  QSignalSpy frames(&hub, &PlayerHub::analyserDataReceived);
  FakePipe in;
  FakePipe out;
  FeedRelay relay(&in, &out, m_path);
  relay.start();
  in.feed("{\"v\":2,\"action\":\"hello\",\"host\":\"a\",\"spectrum\":true}");
  in.feed("{\"v\":2,\"action\":\"set_info\",\"name\":\"song\",\"isPlay\":true}");
  QTRY_VERIFY(hub.hasPlayer());
  hub.requestAnalyserData();
  QTRY_VERIFY(out.written.contains("get_analyser_data_array"));
  in.feed("{\"v\":2,\"action\":\"spectrum\",\"data\":\"" + QByteArray(128, 'x').toBase64() + "\"}");
  QTRY_COMPARE(frames.count(), 1);
}

QTEST_GUILESS_MAIN(TestHub)

#include "tst_hub.moc"
