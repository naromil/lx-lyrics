/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#include "app/globalhotkey.h"

#include <QCoreApplication>
#include <QDebug>
#include <QFileInfo>
#include <QGuiApplication>
#include <QSocketNotifier>
#include <QStandardPaths>

#include <array>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace {

constexpr int kHelperFd = 3;

QString helperPath()
{
  const QString name = QStringLiteral("lx-lyrics-hotkey");
  const QString beside = QCoreApplication::applicationDirPath() + QLatin1Char('/') + name;
  return QFileInfo(beside).isExecutable() ? beside : QStandardPaths::findExecutable(name);
}

} // namespace

GlobalHotkey::GlobalHotkey(QObject* parent)
  : QObject(parent)
{
}

GlobalHotkey::~GlobalHotkey()
{
  closePipe();
  if (m_helper.state() != QProcess::NotRunning) {
    m_helper.terminate();
    if (!m_helper.waitForFinished(500)) {
      m_helper.kill();
      m_helper.waitForFinished(500);
    }
  }
}

void GlobalHotkey::start()
{
  const QString helper = helperPath();
  if (helper.isEmpty()) {
    qWarning() << "hotkey: lx-lyrics-hotkey not found; there is no global shortcut";
    return;
  }
  std::array<int, 2> fds{};
  if (::pipe2(fds.data(), O_CLOEXEC | O_NONBLOCK) != 0) {
    qWarning() << "hotkey: cannot create a pipe; there is no global shortcut";
    return;
  }

  const int writeFd = fds[1];
  m_readFd = fds[0];
  m_helper.setStandardInputFile(QProcess::nullDevice());
  m_helper.setProcessChannelMode(QProcess::ForwardedChannels);
  m_helper.setChildProcessModifier([writeFd] {
    // dup2 clears close-on-exec, except onto the same number.
    if (writeFd == kHelperFd)
      ::fcntl(kHelperFd, F_SETFD, 0);
    else
      ::dup2(writeFd, kHelperFd);
  });
  m_helper.start(helper, {QStringLiteral("--pipe-fd"), QString::number(kHelperFd),
                          QStringLiteral("--accelerator"), QStringLiteral("CTRL+ALT+l"),
                          QStringLiteral("--app-id"), QGuiApplication::desktopFileName()});
  const bool started = m_helper.waitForStarted(2000);
  ::close(writeFd); // The helper holds the only write end now: its exit is our EOF.
  if (!started) {
    qWarning() << "hotkey: cannot start" << helper << m_helper.errorString();
    closePipe();
    return;
  }
  m_notifier = new QSocketNotifier(m_readFd, QSocketNotifier::Read, this);
  connect(m_notifier, &QSocketNotifier::activated, this, &GlobalHotkey::readLines);
}

void GlobalHotkey::closePipe()
{
  delete m_notifier;
  m_notifier = nullptr;
  if (m_readFd >= 0)
    ::close(m_readFd);
  m_readFd = -1;
}

void GlobalHotkey::readLines()
{
  std::array<char, 512> chunk{};
  const ssize_t count = ::read(m_readFd, chunk.data(), chunk.size());
  if (count < 0 && (errno == EAGAIN || errno == EINTR))
    return;
  if (count <= 0) {
    m_notifier->setEnabled(false); // The helper is gone, and the shortcut with it.
    emit triggerChanged({});
    return;
  }
  m_buffer.append(chunk.data(), count);
  for (qsizetype newline = m_buffer.indexOf('\n'); newline >= 0; newline = m_buffer.indexOf('\n')) {
    const QString line = QString::fromUtf8(m_buffer.left(newline));
    m_buffer.remove(0, newline + 1);
    if (line == QLatin1String("toggle")) {
      emit pressed();
    } else if (line.startsWith(QLatin1String("ready "))) {
      qInfo() << "hotkey: bound to" << line.mid(6);
      emit triggerChanged(line.mid(6));
    } else {
      qWarning() << "hotkey:" << line;
    }
  }
}
