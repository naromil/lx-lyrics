/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#pragma once

#include <QByteArray>
#include <QHash>
#include <QLocalSocket>
#include <QObject>
#include <QStringList>
#include <QTimer>

class QIODevice;

// `lx-lyrics-app --player-feed`: the end of the wire a player's adapter spawns
// (docs/protocol.md §2). It owns no window. It carries the adapter's lines to
// the one running app and the app's lines back, and starts the app when none is
// running.
//
// It remembers the last line of each kind, so an app that is quit and reopened
// while the player keeps going learns at once what is playing. An app the user
// quit is not restarted from here: the relay waits for it to come back.
class FeedRelay : public QObject {
  Q_OBJECT

public:
  // `source` / `sink` = the adapter's pipes (stdin / stdout).
  FeedRelay(QIODevice* source, QIODevice* sink, QString socketPath, QObject* parent = nullptr);
  ~FeedRelay() override;

  void start();

signals:
  // No app is listening: start one. Emitted at most once per relay.
  void appNeeded();
  // The session is over: 0 when the player left, 1 when the app refused the
  // feed (a protocol error, §7).
  void finished(int exitCode);

private:
  void readSource();
  void forward(const QByteArray& line);
  void onConnected();
  void onDisconnected();
  void onConnectFailed();
  void finish(int exitCode);

  QIODevice* m_source;
  QIODevice* m_sink;
  QString m_socketPath;
  QLocalSocket m_socket;
  QTimer m_retry;
  QByteArray m_buffer;
  // The last line per slot (see slotFor() in the .cpp), replayed on connect.
  QHash<QByteArray, QByteArray> m_last;
  bool m_appRequested = false;
  bool m_everConnected = false;
  // The next connection attempt decides whether the app threw this feed out
  // (it still answers) or went away (it does not).
  bool m_checkingRefusal = false;
  bool m_finished = false;
};
