/*  This file was part of the KDE libraries

    SPDX-FileCopyrightText: 2021 Tomaz Canabrava <tcanabrava@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "sshmanagerplugin.h"

#include "sshconnectionbuilder.h"
#include "sshmanagermodel.h"
#include "sshmanagerpluginwidget.h"

#include "ProcessInfo.h"
#include "session/SessionController.h"

#include <QDockWidget>
#include <QListView>
#include <QMainWindow>
#include <QMenuBar>
#include <QPersistentModelIndex>
#include <QPointer>
#include <QSortFilterProxyModel>
#include <QStandardItemModel>
#include <QTimer>

#include <KActionCollection>
#include <KCommandBar>
#include <KCrash>
#include <KLocalizedString>
#include <KMessageBox>
#include <KPluginFactory>
#include <KShell>
#include <QSettings>
#include <kcommandbar.h>

#include "MainWindow.h"
#include "terminalDisplay/TerminalDisplay.h"

K_PLUGIN_CLASS_WITH_JSON(SSHManagerPlugin, "konsole_sshmanager.json")

struct SSHManagerPluginPrivate {
    SSHManagerModel model;

    QMap<Konsole::MainWindow *, SSHManagerTreeWidget *> widgetForWindow;
    QMap<Konsole::MainWindow *, QDockWidget *> dockForWindow;
    QMap<Konsole::MainWindow *, QPointer<QAction>> quickAccessForWindow;
};

SSHManagerPlugin::SSHManagerPlugin(QObject *object, const QVariantList &args)
    : Konsole::IKonsolePlugin(object, args)
    , d(std::make_unique<SSHManagerPluginPrivate>())
{
    setName(QStringLiteral("SshManager"));
    KCrash::initialize();
}

SSHManagerPlugin::~SSHManagerPlugin()
{
}

void SSHManagerPlugin::createWidgetsForMainWindow(Konsole::MainWindow *mainWindow)
{
    auto *sshDockWidget = new QDockWidget(mainWindow);
    auto *managerWidget = new SSHManagerTreeWidget();
    managerWidget->setModel(&d->model);
    sshDockWidget->setWidget(managerWidget);
    sshDockWidget->setWindowTitle(i18n("SSH Manager"));
    sshDockWidget->setObjectName(QStringLiteral("SSHManagerDock"));
    sshDockWidget->setVisible(false);
    sshDockWidget->setAllowedAreas(Qt::DockWidgetArea::LeftDockWidgetArea | Qt::DockWidgetArea::RightDockWidgetArea);

    mainWindow->addDockWidget(Qt::LeftDockWidgetArea, sshDockWidget);

    d->widgetForWindow[mainWindow] = managerWidget;
    d->dockForWindow[mainWindow] = sshDockWidget;

    connect(managerWidget, &SSHManagerTreeWidget::requestNewTab, this, [mainWindow] {
        mainWindow->newTab();
    });

    connect(managerWidget, &SSHManagerTreeWidget::requestRemoteConnection, this, [mainWindow](const SSHConfigurationData &data) {
        Q_EMIT mainWindow->remoteTmuxConnectionRequested(SSHConnectionBuilder::tmuxOptions(data));
    });

    connect(managerWidget, &SSHManagerTreeWidget::quickAccessShortcutChanged, this, [this](QKeySequence s) {
        for (auto it = d->quickAccessForWindow.cbegin(); it != d->quickAccessForWindow.cend(); ++it) {
            if (it.key() && it.value()) {
                it.key()->actionCollection()->setDefaultShortcut(it.value(), s);
            }
        }

        QString sequenceText = s.toString();
        QSettings settings;
        settings.beginGroup(QStringLiteral("plugins"));
        settings.beginGroup(QStringLiteral("sshplugin"));
        settings.setValue(QStringLiteral("ssh_shortcut"), sequenceText);
        settings.sync();
    });
}

QList<QAction *> SSHManagerPlugin::menuBarActions(Konsole::MainWindow *mainWindow) const
{
    Q_UNUSED(mainWindow)

    QAction *toggleVisibilityAction = new QAction(i18n("Show SSH Manager"), mainWindow);
    toggleVisibilityAction->setCheckable(true);
    mainWindow->actionCollection()->setDefaultShortcut(toggleVisibilityAction, QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_F2));
    connect(toggleVisibilityAction, &QAction::triggered, d->dockForWindow[mainWindow], &QDockWidget::setVisible);
    connect(d->dockForWindow[mainWindow], &QDockWidget::visibilityChanged, toggleVisibilityAction, &QAction::setChecked);

    return {toggleVisibilityAction};
}

#include <iostream>

void SSHManagerPlugin::activeViewChanged(Konsole::SessionController *controller, Konsole::MainWindow *mainWindow)
{
    Q_ASSERT(controller);
    Q_ASSERT(mainWindow);

    auto terminalDisplay = controller->view();

    QAction *quickAccess = d->quickAccessForWindow.value(mainWindow);
    if (!quickAccess) {
        quickAccess = new QAction(i18n("Open a Remote kmux Connection"), mainWindow);
        d->quickAccessForWindow.insert(mainWindow, quickAccess);
        connect(mainWindow, &QObject::destroyed, this, [this, mainWindow]() {
            d->quickAccessForWindow.remove(mainWindow);
            d->widgetForWindow.remove(mainWindow);
            d->dockForWindow.remove(mainWindow);
        });

        QSettings settings;
        settings.beginGroup(QStringLiteral("plugins"));
        settings.beginGroup(QStringLiteral("sshplugin"));

        const QKeySequence def(Qt::CTRL | Qt::ALT | Qt::Key_H);
        const QString defText = def.toString();
        const QString entry = settings.value(QStringLiteral("ssh_shortcut"), defText).toString();
        const QKeySequence shortcutEntry(entry);

        mainWindow->actionCollection()->setDefaultShortcut(quickAccess, shortcutEntry);

        QPointer<Konsole::MainWindow> windowGuard(mainWindow);
        connect(quickAccess, &QAction::triggered, this, [this, windowGuard] {
            if (!windowGuard) {
                return;
            }
            auto bar = new KCommandBar(windowGuard);
            QList<QAction *> actions;
            for (int i = 0; i < d->model.rowCount(); i++) {
                QModelIndex folder = d->model.index(i, 0);
                for (int e = 0; e < d->model.rowCount(folder); e++) {
                    QPersistentModelIndex idx(d->model.index(e, 0, folder));
                    QAction *act = new QAction(idx.data().toString(), bar);
                    connect(act, &QAction::triggered, this, [this, idx, windowGuard] {
                        if (!idx.isValid() || !windowGuard) {
                            return;
                        }
                        const auto *item = d->model.itemFromIndex(idx);
                        if (!item) {
                            return;
                        }
                        const auto data = item->data(SSHManagerModel::SSHRole).value<SSHConfigurationData>();
                        Q_EMIT windowGuard->remoteTmuxConnectionRequested(SSHConnectionBuilder::tmuxOptions(data));
                    });
                    actions.append(act);
                }
            }

            if (actions.isEmpty()) // no ssh config found, must give feedback to the user about that
            {
                const QString feedbackMessage = i18n("No saved SSH config found. You can add one on Plugins -> SSH Manager");
                const QString feedbackTitle = i18n("Plugins - SSH Manager");
                KMessageBox::error(windowGuard, feedbackMessage, feedbackTitle);
                bar->deleteLater();
                return;
            }

            QVector<KCommandBar::ActionGroup> groups;
            groups.push_back(KCommandBar::ActionGroup{i18n("Remote Hosts"), actions});
            bar->setActions(groups);
            bar->show();
        });
    }

    if (!terminalDisplay->actions().contains(quickAccess)) {
        terminalDisplay->addAction(quickAccess);
    }

    if (mainWindow && d->widgetForWindow.contains(mainWindow)) {
        d->widgetForWindow[mainWindow]->setCurrentController(controller);
    }
}

void SSHManagerPlugin::requestConnection(QSortFilterProxyModel *filterModel,
                                         QStandardItemModel *model,
                                         Konsole::SessionController *controller,
                                         const QModelIndex &idx)
{
    if (!controller) {
        return;
    }

    auto sourceIdx = filterModel ? filterModel->mapToSource(idx) : idx;
    if (sourceIdx.parent() == model->invisibleRootItem()->index()) {
        return;
    }

#ifndef Q_OS_WIN
    Konsole::ProcessInfo *info = controller->session()->getProcessInfo();
    bool ok = false;
    QString processName = info->name(&ok);
    if (!ok) {
        KMessageBox::error(nullptr, i18n("Could not get the process name, assume that we can't request a connection"), i18n("Error issuing SSH Command"));
        return;
    }

    if (!QVector<QString>({QStringLiteral("fish"),
                           QStringLiteral("bash"),
                           QStringLiteral("dash"),
                           QStringLiteral("sh"),
                           QStringLiteral("csh"),
                           QStringLiteral("ksh"),
                           QStringLiteral("zsh")})
             .contains(processName)) {
        KMessageBox::error(nullptr, i18n("Can't issue SSH command outside the shell application (eg, bash, zsh, sh)"), i18n("Error issuing SSH Command"));
        return;
    }
#else
    // FIXME: Can we do this on windows?
#endif

    auto item = model->itemFromIndex(sourceIdx);
    auto data = item->data(SSHManagerModel::SSHRole).value<SSHConfigurationData>();

    QStringList quotedCommand;
    const QStringList sshArguments = SSHConnectionBuilder::sshCommand(data);
    quotedCommand.reserve(sshArguments.size());
    for (const QString &argument : sshArguments) {
        quotedCommand << KShell::quoteArg(argument);
    }

    controller->session()->sendTextToTerminal(quotedCommand.join(QLatin1Char(' ')), QLatin1Char('\r'));
    if (controller->session()->views().count()) {
        controller->session()->views().at(0)->setFocus(Qt::MouseFocusReason);
    }
}

#include "moc_sshmanagerplugin.cpp"
#include "sshmanagerplugin.moc"
