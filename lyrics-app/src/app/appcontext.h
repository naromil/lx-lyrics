/*
 * SPDX-License-Identifier: Apache-2.0
 * Portions derived from lx-music-desktop (https://github.com/lyswhut/lx-music-desktop),
 * Copyright (c) lyswhut, licensed under Apache-2.0.
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#pragma once

#include <QObject>
#include <QPointer>
#include <QWidget>

#include <memory>

#include "app/spectrumbridge.h"
#include "app/spectrumtransport.h"
#include "bridge/pausehide.h"
#include "clioptions.h"
#include "config/desktoplyricconfig.h"
#include "host/playerhub.h"
#include "i18n/translationmanager.h"

// Shared application state. Later tasks attach the lyric renderer here.
class AppContext : public QObject {
  Q_OBJECT

public:
  explicit AppContext(CliOptions cli, QObject* parent = nullptr)
    : QObject(parent)
    , cli(cli)
  {
  }

  CliOptions cli;
  DesktopLyricConfig config;
  // Attached in main() after config.load() so a persisted common.langId is
  // applied at startup; parented to AppContext for app-wide access.
  std::unique_ptr<TranslationManager> i18n;
  QPointer<QWidget> mainWindow;

  // The connected players (docs/protocol.md). Created in main() outside --demo,
  // where its signals are wired into the pipeline.
  std::unique_ptr<PlayerHub> playerHub;
  // Pause-faint watcher (port of usePauseHide.ts). Always present so the
  // window honors desktopLyric.pauseHide regardless of the connection mode.
  std::unique_ptr<PauseHide> pauseHide;
  // Spectrum-only wiring for the visualizer (task 2.11): forwards analyser
  // frames to the SpectrumWidget and gates its loop off play + the
  // audioVisualization setting. Created in main() in BOTH modes — players and
  // --demo — each with its own transport.
  std::unique_ptr<SpectrumTransport> spectrumTransport;
  std::unique_ptr<SpectrumBridge> spectrumBridge;
};
