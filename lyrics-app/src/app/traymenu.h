/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#pragma once

#include <QMenu>
#include <QObject>
#include <QString>
#include <QSystemTrayIcon>

class DesktopLyricConfig;
class QAction;
class TranslationManager;

// The app's one always-reachable control: which player it follows, show/hide,
// lock, settings and quit. The two checkable entries are the config keys
// themselves, so the tray, the settings dialog, the window's own buttons and
// the shortcut can never disagree.
class TrayMenu : public QObject {
  Q_OBJECT

public:
  TrayMenu(DesktopLyricConfig& config, TranslationManager& i18n, QObject* parent = nullptr);

  void setPlayer(const QString& name);
  void setTrigger(const QString& trigger);

signals:
  void settingsRequested();
  void quitRequested();

private:
  void retranslate();
  void refreshChecks();

  DesktopLyricConfig& m_config;
  TranslationManager& m_i18n;
  QMenu m_menu;
  QSystemTrayIcon m_icon;
  QAction* m_playerLine = nullptr;
  QAction* m_show = nullptr;
  QAction* m_lock = nullptr;
  QAction* m_settings = nullptr;
  QAction* m_quit = nullptr;
  QString m_player;
  QString m_trigger;
};
