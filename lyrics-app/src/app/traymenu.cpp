/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 LX Lyrics contributors.
 */
#include "app/traymenu.h"

#include "config/desktoplyricconfig.h"
#include "i18n/translationmanager.h"

#include <QAction>
#include <QApplication>

namespace {

const QString kEnableKey = QStringLiteral("desktopLyric.enable");
const QString kLockKey = QStringLiteral("desktopLyric.isLock");

} // namespace

TrayMenu::TrayMenu(DesktopLyricConfig& config, TranslationManager& i18n, QObject* parent)
  : QObject(parent)
  , m_config(config)
  , m_i18n(i18n)
{
  m_playerLine = m_menu.addAction(QString());
  m_playerLine->setEnabled(false);
  m_menu.addSeparator();
  m_show = m_menu.addAction(QString());
  m_show->setCheckable(true);
  m_lock = m_menu.addAction(QString());
  m_lock->setCheckable(true);
  m_settings = m_menu.addAction(QString());
  m_menu.addSeparator();
  m_quit = m_menu.addAction(QString());

  connect(m_show, &QAction::triggered, this, [this](bool on) {
    m_config.set(kEnableKey, on);
  });
  connect(m_lock, &QAction::triggered, this, [this](bool on) {
    m_config.set(kLockKey, on);
  });
  connect(m_settings, &QAction::triggered, this, &TrayMenu::settingsRequested);
  connect(m_quit, &QAction::triggered, this, &TrayMenu::quitRequested);
  connect(&m_config, &DesktopLyricConfig::anySettingChanged, this, &TrayMenu::refreshChecks);
  connect(&m_i18n, &TranslationManager::languageChanged, this, &TrayMenu::retranslate);

  // A click on the icon shows or hides the lyrics; the menu is on right-click.
  connect(&m_icon, &QSystemTrayIcon::activated, this,
          [this](QSystemTrayIcon::ActivationReason why) {
            if (why == QSystemTrayIcon::Trigger)
              m_config.set(kEnableKey, !m_config.isEnable());
          });

  retranslate();
  refreshChecks();
  m_icon.setIcon(QApplication::windowIcon());
  m_icon.setContextMenu(&m_menu);
  m_icon.show();
}

void TrayMenu::setPlayer(const QString& name)
{
  m_player = name;
  retranslate();
}

void TrayMenu::setTrigger(const QString& trigger)
{
  m_trigger = trigger;
  retranslate();
}

void TrayMenu::retranslate()
{
  const QString player = m_player.isEmpty() ? m_i18n.tr(QStringLiteral("lxlyrics__tray_no_player"))
                                            : m_i18n.tr(QStringLiteral("lxlyrics__tray_player"))
                                                .replace(QStringLiteral("{name}"), m_player);
  m_playerLine->setText(player);
  QString show = m_i18n.tr(QStringLiteral("setting__desktop_lyric_enable"));
  if (!m_trigger.isEmpty())
    show += QLatin1Char('\t') + m_trigger; // Right-aligned, like any menu shortcut.
  m_show->setText(show);
  m_lock->setText(m_i18n.tr(QStringLiteral("setting__desktop_lyric_lock")));
  m_settings->setText(m_i18n.tr(QStringLiteral("lxlyrics__control_bar_settings")));
  m_quit->setText(m_i18n.tr(QStringLiteral("lxlyrics__tray_quit")));
  m_icon.setToolTip(QStringLiteral("LX Lyrics\n") + player);
}

void TrayMenu::refreshChecks()
{
  m_show->setChecked(m_config.isEnable());
  m_lock->setChecked(m_config.isLock());
}
