/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#include "host/playerhub.h"

#include <QDebug>
#include <QLocalSocket>

#include <algorithm>
#include <cmath>
#include <utility>

PlayerHub::PlayerHub(QObject* parent)
  : QObject(parent)
{
  m_server.setSocketOptions(QLocalServer::UserAccessOption);
  connect(&m_server, &QLocalServer::newConnection, this, &PlayerHub::accept);
}

PlayerHub::~PlayerHub()
{
  close();
}

bool PlayerHub::listen(const QString& path)
{
  QLocalServer::removeServer(path);
  if (!m_server.listen(path)) {
    qCritical() << "cannot listen for players on" << path << m_server.errorString();
    return false;
  }
  return true;
}

void PlayerHub::close()
{
  m_server.close();
  m_followed = nullptr;
  for (const auto& player : m_players) {
    player->feed->disconnect(this);
    player->socket->disconnect(this);
  }
  m_players.clear();
}

QString PlayerHub::playerName() const
{
  return m_followed != nullptr ? m_followed->feed->hostName() : QString();
}

bool PlayerHub::isPlaying() const
{
  return m_followed != nullptr && m_followed->playing;
}

void PlayerHub::requestAnalyserData()
{
  if (m_followed != nullptr)
    m_followed->feed->requestAnalyserData();
}

void PlayerHub::accept()
{
  while (QLocalSocket* socket = m_server.nextPendingConnection()) {
    auto player = std::make_unique<Player>();
    player->socket.reset(socket);
    socket->setParent(nullptr);
    player->feed = std::make_unique<FeedReader>(socket, socket);
    wire(player.get());
    m_players.push_back(std::move(player));
  }
}

void PlayerHub::wire(Player* player)
{
  FeedReader* feed = player->feed.get();

  connect(feed, &FeedReader::infoReceived, this, [this, player](const TrackSnapshot& info) {
    player->track = info;
    player->offsetMs = 0;
    const bool wasFollowed = player == m_followed;
    setPlayback(player, info.isPlay, info.playedTimeMs); // May follow it, snapshot included.
    if (wasFollowed)
      emit infoReceived(info);
    else if (m_followed == nullptr)
      follow(player);
  });
  connect(feed, &FeedReader::lyricReceived, this, [this, player](const LyricSnapshot& lyric) {
    player->track.lrc = lyric.lrc;
    player->track.tlrc = lyric.tlrc;
    player->track.rlrc = lyric.rlrc;
    player->track.lxlrc = lyric.lxlrc;
    if (player == m_followed)
      emit lyricReceived(lyric);
  });
  connect(feed, &FeedReader::statusReceived, this, [this, player](const PlaybackSnapshot& status) {
    setPlayback(player, status.isPlay, status.playedTimeMs);
    if (player == m_followed)
      emit statusReceived(status);
  });
  connect(feed, &FeedReader::playReceived, this, [this, player](qint64 timeMs) {
    setPlayback(player, true, timeMs);
    if (player == m_followed)
      emit playReceived(timeMs);
  });
  connect(feed, &FeedReader::pauseReceived, this, [this, player] {
    setPlayback(player, false, positionOf(*player));
    if (player == m_followed)
      emit pauseReceived();
  });
  connect(feed, &FeedReader::stopReceived, this, [this, player] {
    setPlayback(player, false, 0);
    if (player == m_followed)
      emit stopReceived();
  });
  connect(feed, &FeedReader::offsetReceived, this, [this, player](qint64 offsetMs) {
    player->offsetMs = offsetMs;
    if (player == m_followed)
      emit offsetReceived(offsetMs);
  });
  connect(feed, &FeedReader::playbackRateReceived, this, [this, player](double rate) {
    // Same range the lyric pipeline accepts (§6).
    if (std::isfinite(rate) && rate >= 0.25 && rate <= 4.0) {
      player->positionMs = positionOf(*player);
      player->since.start();
      player->rate = rate;
    }
    if (player == m_followed)
      emit playbackRateReceived(rate);
  });
  connect(feed, &FeedReader::fullscreenReceived, this, [this, player](bool isFullscreen) {
    player->fullscreen = isFullscreen;
    if (player == m_followed)
      emit fullscreenReceived(isFullscreen);
  });
  connect(feed, &FeedReader::analyserDataReceived, this, [this, player](const QByteArray& data) {
    if (player == m_followed)
      emit analyserDataReceived(data);
  });
  connect(feed, &FeedReader::openSettingsRequested, this, &PlayerHub::openSettingsRequested);

  // Both can fire from inside the feed's own dispatch, so the player is
  // dropped a turn later. A protocol error (§7) ends that player's session
  // only: its relay sees the closed socket and exits non-zero.
  connect(
    feed, &FeedReader::exited, this,
    [this, player] {
      drop(player);
    },
    Qt::QueuedConnection);
  connect(
    feed, &FeedReader::protocolError, this,
    [this, player](const QString&) {
      drop(player);
    },
    Qt::QueuedConnection);
}

qint64 PlayerHub::positionOf(const Player& player)
{
  if (!player.playing || !player.since.isValid())
    return player.positionMs;
  return player.positionMs +
         static_cast<qint64>(static_cast<double>(player.since.elapsed()) * player.rate);
}

void PlayerHub::setPlayback(Player* player, bool playing, qint64 positionMs)
{
  const bool started = playing && !player->playing;
  player->playing = playing;
  player->positionMs = positionMs;
  player->since.start();
  if (started) {
    player->startedPlaying = ++m_startCounter;
    if (player != m_followed)
      follow(player); // The last player to start playing wins.
  }
}

void PlayerHub::follow(Player* player)
{
  m_followed = player;
  emit playerChanged();
  if (player == nullptr) {
    emit fullscreenReceived(false);
    emit stopReceived();
    return;
  }

  qInfo() << "following" << player->feed->hostName();
  TrackSnapshot track = player->track;
  track.isPlay = player->playing;
  track.playedTimeMs = positionOf(*player);
  emit fullscreenReceived(player->fullscreen);
  emit infoReceived(track);
  emit offsetReceived(player->offsetMs);
  emit playbackRateReceived(player->rate);
}

void PlayerHub::drop(Player* player)
{
  const auto it = std::find_if(m_players.begin(), m_players.end(), [player](const auto& candidate) {
    return candidate.get() == player;
  });
  if (it == m_players.end())
    return; // Already gone: exited and protocolError can both be queued.

  const std::unique_ptr<Player> dropped = std::move(*it);
  m_players.erase(it);
  dropped->feed->disconnect(this);
  if (dropped.get() != m_followed)
    return;

  // Next: whoever is playing and started last, else whoever played last.
  Player* next = nullptr;
  for (const auto& candidate : m_players) {
    if (!candidate->feed->isReady())
      continue;
    if (next == nullptr || std::pair(candidate->playing, candidate->startedPlaying) >
                             std::pair(next->playing, next->startedPlaying))
      next = candidate.get();
  }
  follow(next);
}
