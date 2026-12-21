/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#pragma once

#include <QDir>
#include <QStandardPaths>
#include <QString>

// Where the running app listens for players (docs/protocol.md §2): one socket
// per user, in the per-user runtime directory. LX_LYRICS_SOCKET overrides it
// (tests, or a second, separate instance).
inline QString feedSocketPath()
{
  QString overridden = qEnvironmentVariable("LX_LYRICS_SOCKET");
  if (!overridden.isEmpty())
    return overridden;
  return QDir(QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation))
    .filePath(QStringLiteral("lx-lyrics.sock"));
}
