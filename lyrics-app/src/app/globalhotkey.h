/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#pragma once

#include <QByteArray>
#include <QObject>
#include <QProcess>
#include <QString>

class QSocketNotifier;

// The app's one global shortcut. The key itself belongs to the desktop (XDG
// GlobalShortcuts portal), reached through the lx-lyrics-hotkey helper beside
// the app, which reports on descriptor 3: `ready <trigger>`,
// `unavailable <reason>`, then `toggle` per press.
class GlobalHotkey : public QObject {
  Q_OBJECT

public:
  explicit GlobalHotkey(QObject* parent = nullptr);
  ~GlobalHotkey() override;

  void start();

signals:
  void pressed();
  // The key the desktop bound, in its own words; empty when there is none.
  void triggerChanged(const QString& trigger);

private:
  void readLines();
  void closePipe();

  QProcess m_helper;
  QSocketNotifier* m_notifier = nullptr;
  int m_readFd = -1;
  QByteArray m_buffer;
};
