/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#include "host/feedrelay.h"

#include <QDebug>
#include <QIODevice>
#include <QJsonDocument>
#include <QJsonObject>

#include <array>
#include <utility>

namespace {

constexpr int kStartupRetryMs = 100;
constexpr int kIdleRetryMs = 2000;
constexpr int kRefusalCheckMs = 200;
constexpr qsizetype kMaxLineBytes = 1024 * 1024; // protocol §2

// Replay order; the state lines share one slot because only the latest counts.
constexpr std::array kSlots{"hello", "set_info",         "set_lyric",     "set_offset",
                            "state", "set_playbackRate", "set_fullscreen"};

QByteArray slotFor(const QByteArray& action)
{
  if (action == "set_status" || action == "set_play" || action == "set_pause" ||
      action == "set_stop")
    return "state";
  for (const char* slot : kSlots) {
    if (action == slot)
      return action;
  }
  return {}; // open_settings, spectrum: only meaningful at the moment they are sent.
}

} // namespace

FeedRelay::FeedRelay(QIODevice* source, QIODevice* sink, QString socketPath, QObject* parent)
  : QObject(parent)
  , m_source(source)
  , m_sink(sink)
  , m_socketPath(std::move(socketPath))
{
  m_retry.setSingleShot(true);
  connect(&m_retry, &QTimer::timeout, this, [this] {
    m_socket.connectToServer(m_socketPath);
  });

  connect(&m_socket, &QLocalSocket::connected, this, &FeedRelay::onConnected);
  connect(&m_socket, &QLocalSocket::disconnected, this, &FeedRelay::onDisconnected);
  // Queued: a refused unix connect reports from inside connectToServer().
  connect(
    &m_socket, &QLocalSocket::errorOccurred, this,
    [this] {
      if (m_socket.state() == QLocalSocket::UnconnectedState && !m_retry.isActive())
        onConnectFailed();
    },
    Qt::QueuedConnection);
  connect(&m_socket, &QLocalSocket::readyRead, this, [this] {
    m_sink->write(m_socket.readAll());
  });

  connect(m_source, &QIODevice::readyRead, this, &FeedRelay::readSource);
  connect(m_source, &QIODevice::readChannelFinished, this, [this] {
    readSource();
    finish(0);
  });
}

FeedRelay::~FeedRelay()
{
  // The socket reports its own end while it is destroyed, after m_retry is gone.
  m_socket.disconnect(this);
}

void FeedRelay::start()
{
  m_socket.connectToServer(m_socketPath);
}

void FeedRelay::readSource()
{
  m_buffer += m_source->readAll();
  for (qsizetype newline = m_buffer.indexOf('\n'); newline >= 0; newline = m_buffer.indexOf('\n')) {
    forward(m_buffer.left(newline + 1));
    m_buffer.remove(0, newline + 1);
  }
  if (m_buffer.size() > kMaxLineBytes) {
    qWarning() << "feed: a line from the player exceeds 1 MiB; ending the session";
    finish(1);
  }
}

void FeedRelay::forward(const QByteArray& line)
{
  // The app is the one that validates (§7). This only sorts lines for replay.
  const QByteArray action =
    QJsonDocument::fromJson(line).object().value(QStringLiteral("action")).toString().toUtf8();
  if (action == "set_info") {
    // A new track: what was said about the old one no longer holds.
    m_last.remove("set_lyric");
    m_last.remove("set_offset");
    m_last.remove("state");
  }
  if (const QByteArray slot = slotFor(action); !slot.isEmpty())
    m_last.insert(slot, line);

  if (m_socket.state() == QLocalSocket::ConnectedState)
    m_socket.write(line);
}

void FeedRelay::onConnected()
{
  if (m_checkingRefusal) {
    // The app is alive and still closed this feed: it refused what it was sent.
    qWarning() << "feed: the lyrics app refused this player's feed; ending the session";
    finish(1);
    return;
  }
  m_everConnected = true;
  for (const char* slot : kSlots) {
    if (const auto it = m_last.constFind(slot); it != m_last.constEnd())
      m_socket.write(*it);
  }
}

void FeedRelay::onDisconnected()
{
  if (m_finished || m_checkingRefusal)
    return;
  m_checkingRefusal = true;
  m_retry.start(kRefusalCheckMs);
}

void FeedRelay::onConnectFailed()
{
  if (m_finished)
    return;
  if (m_checkingRefusal) {
    m_checkingRefusal = false; // The app is gone, not angry: wait for it to come back.
    m_appRequested = true;     // The user quit it; do not bring it back.
  }
  if (!m_appRequested) {
    m_appRequested = true;
    emit appNeeded();
  }
  m_retry.start(m_everConnected ? kIdleRetryMs : kStartupRetryMs);
}

void FeedRelay::finish(int exitCode)
{
  if (m_finished)
    return;
  m_finished = true;
  m_retry.stop();
  // Let the last lines (a stop, usually) reach the app before the socket goes.
  if (m_socket.state() == QLocalSocket::ConnectedState) {
    m_socket.flush();
    m_socket.waitForBytesWritten(200);
  }
  m_socket.abort();
  emit finished(exitCode);
}
