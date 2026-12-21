/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#pragma once

#include <QElapsedTimer>
#include <QLocalServer>
#include <QObject>
#include <QString>

#include <memory>
#include <vector>

#include "host/feedreader.h"
#include "host/feedtypes.h"

class QLocalSocket;

// Every player that is connected to the app, and the one the window follows.
//
// Each connection is a FeedReader over the app's socket (docs/protocol.md §2).
// The last player to start playing is followed; the others are kept up to date
// so the window can switch to them the moment they are needed. The signals
// below carry the followed player's messages only, plus a full snapshot
// whenever the followed player changes.
class PlayerHub : public QObject {
  Q_OBJECT

public:
  explicit PlayerHub(QObject* parent = nullptr);
  ~PlayerHub() override;

  // Listens on `path`, replacing a socket file a crashed app left behind. Only
  // call it while holding the single-instance lock.
  bool listen(const QString& path);
  // Stops listening first, then drops the players: a relay tells "the app quit"
  // from "the app refused me" by whether the socket still answers.
  void close();

  [[nodiscard]] bool hasPlayer() const { return m_followed != nullptr; }
  // The followed player's hello name, empty when there is none.
  [[nodiscard]] QString playerName() const;
  [[nodiscard]] bool isPlaying() const;
  // Ask the followed player for a spectrum frame (no-op without an analyser).
  void requestAnalyserData();

signals:
  void infoReceived(const TrackSnapshot& info);
  void lyricReceived(const LyricSnapshot& lyric);
  void statusReceived(const PlaybackSnapshot& status);
  void offsetReceived(qint64 tempOffset);
  void playbackRateReceived(double rate);
  void playReceived(qint64 timeMs);
  void pauseReceived();
  void stopReceived();
  void fullscreenReceived(bool isFullscreen);
  void analyserDataReceived(const QByteArray& data);
  void openSettingsRequested();
  // The followed player changed, or the last one left.
  void playerChanged();

private:
  struct Player {
    std::unique_ptr<QLocalSocket> socket;
    std::unique_ptr<FeedReader> feed;
    TrackSnapshot track;
    bool playing = false;
    qint64 positionMs = 0; // at `since`
    QElapsedTimer since;
    qint64 offsetMs = 0;
    double rate = 1.0;
    bool fullscreen = false;
    quint64 startedPlaying = 0; // order of the last start, 0 = never
  };

  void accept();
  void wire(Player* player);
  void setPlayback(Player* player, bool playing, qint64 positionMs);
  void follow(Player* player);
  void drop(Player* player);
  [[nodiscard]] static qint64 positionOf(const Player& player);

  QLocalServer m_server;
  std::vector<std::unique_ptr<Player>> m_players;
  Player* m_followed = nullptr;
  quint64 m_startCounter = 0;
};
